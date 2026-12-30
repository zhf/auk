# Native storage, formats 1 and 2

A `.teal` file holds one append-only table with a nullable BIGINT `event_id` and a nullable `amount` of one declared type. The SQL engine can use it as either side of a join. There are no stored queries, schema changes, updates or deletes. The file format is experimental. Use CSV export for interchange and keep a backup of important inputs.

## Create, append and read

```sh
make
dir=$(mktemp -d)
./build/teal create "$dir/events.teal" --input examples/events.csv
./build/teal append "$dir/events.teal" --input examples/events.csv
./build/teal info "$dir/events.teal"
./build/teal query --input "$dir/events.teal" --sql "$(cat examples/range.sql)" --bind 3 --bind 7
./build/teal compact "$dir/events.teal" --output "$dir/packed.teal"
./build/teal export "$dir/packed.teal" > "$dir/rows.csv"
```

The database starts at generation 1. Omitting the initial input creates an empty table. Each successful append commits one batch as a new generation, including an empty batch. The example above has 16 rows in two segments at generation 2 and returns `234`. Compaction creates an independent generation 1 with the same rows in one segment. Export writes the CSV header, canonical values and empty fields for NULL. Always direct export to a different path, since shell redirection can truncate the destination before Teal runs.

### Choose a schema

```sh
./build/teal create "$dir/locations.teal" --amount-type text
./build/teal append "$dir/locations.teal" --input examples/locations.csv
./build/teal info "$dir/locations.teal"
./build/teal export "$dir/locations.teal"
```

Create chooses BIGINT by default. It also accepts `--amount-type` with an initial CSV. CSV append uses the stored type. Explicit mismatches and incompatible source tables fail before publication. A native source can supply its own schema on create. Compaction preserves the type. For format 2, `info` includes the version and amount type. Export uses [the typed CSV rules](../tests/SQL.md#m8-typed-inputs-and-disk-joins). Keep the type alongside an exported CSV because the header does not encode it.

Creation and compaction refuse to overwrite existing paths. Both operations stage a new file in the destination directory, commit and validate it, then publish it by creating the final hard link. A process killed during creation may leave a file ending in `.tmp.XXXXXX` with six random characters. Inspect it only after the writer exits. Startup ignores staging files.

Inputs ending in `.teal` use native storage. The existing `.parquet` suffix selects Parquet and other names select CSV. Use `--format teal` to read a primary input with another suffix. The `create` and `append` commands fully load and validate their input before publishing changes. An input cannot simultaneously be its own append destination.

## Streaming catalog reads

Register an existing `.teal` file with `--table events=PATH` or `teal_catalog_file`. Registration pins the exclusive file lock and the validated manifest through catalog destruction. It applies the same root, history and segment checks as normal open, including fallback to a complete prior commit. Each scan reads and validates one segment at a time, with private buffers per reader. The manifest, largest segment and scratch buffers must fit. This trades a second payload read for smaller resident memory. Inspect `teal_catalog_info` for recovery status. The CLI prints recovery and tail warnings to stderr.

For arbitrary named schemas, [packed tables](CATALOG.md#persist-and-run-without-a-sql-compiler) support immutable streaming reads. Their `.tpack` files have a separate format and lifecycle. The commit protocol below applies to `.teal` databases.

## Embedded lifetime

Compile `src/storage/storage.c` and `src/storage/snapshot.c` with `src/range/range.c`, `src/range/types.c`, `src/io/input.c` and `src/io/checksum.c`. Add the [SQL sources](../README.md#embed-teal) for arbitrary statements within the supported grammar. Use POSIX threads in a host compiler build. The [public interface](../include/teal.h) keeps storage handles opaque.

```c
#include "teal.h"

teal_status read_generation(const char *path, teal_snapshot **out, teal_error *error) {
    teal_db *db = NULL;
    *out = NULL;
    teal_status rc = teal_db_open(path, false, &db, error);
    if (rc == TEAL_OK) rc = teal_db_snapshot(db, out);
    teal_db_close(db);
    return rc;
}
```

- `teal_db_create` creates a BIGINT database. Use `teal_db_create_typed(path, initial, amount_type, block_rows, &db, &error)` for an explicit schema. Both return a writable handle. The initial table can be NULL. `teal_db_open` takes a writable flag. Both acquire an exclusive, nonblocking advisory lock until `teal_db_close`. A second opener receives `TEAL_BUSY` even for a read-only open.
- `teal_db_append` borrows its batch only during the call. Writes serialize. A successful append publishes the new snapshot after the final file flush. A brief separate mutex protects publication and reference acquisition. Already pinned readers need no writer lock to run.
- `teal_db_snapshot` pins the latest published generation. Inspect `teal_snapshot_info` for the amount type, recovery, generation, block size, rows, segment count and trailing bytes observed at load. Pass `teal_snapshot_table` to the ordinary query APIs. Release every borrowing statement before `teal_snapshot_release`. Reacquire a snapshot and prepare against it to see a later commit.
- The database owns one snapshot reference. Readers hold independent references that survive append and database close. Finish calls taking the database handle before closing it. The returned snapshot owns its manifest, in-memory columns and index. Only pinned snapshots retain earlier in-memory generations. Arbitrary historical generation selection is unsupported.
- `teal_db_compact` serializes with the writer under the file lock. It rewrites the current snapshot into a new file, using the same block size and the creation protocol. The original stays intact. Switch consumers to the validated destination explicitly.

The original `teal_db_open` API materializes the complete snapshot and checks every live segment. An append shares complete, immutable logical blocks through reference counts. If the final block grows, the writer copies that tail into a new block before adding rows. Each generation owns its block directory, index and manifest. On disk an append writes only new segments, the complete manifest and one root slot. Allow memory for the table, the input batch, new blocks, metadata, pinned tails and query allocations. The 64 MiB CLI operator budget excludes storage and import memory.

## Commit and recovery

1. Validate the batch, construct the replacement snapshot and allocate its complete manifest. Before writing, recheck the file length, active root and manifest against the pinned generation. Keep the old snapshot available to readers.
2. Write immutable segments at the physical end of the file, then the manifest describing all live segments. Flush the file.
3. Replace only the inactive root slot with a checksummed record for the new generation. Flush again. Only now may new readers pin this generation and the writer return success.
4. On creation, additionally reread and validate the staged file, publish its name, unlink the staging name, sync the parent directory and flush the file before acknowledging creation.

The implementation requests `fsync` and, on macOS, `F_FULLFSYNC` for file flushes. Directory synchronization is separate. See the [Apple flush documentation](https://developer.apple.com/library/archive/documentation/System/Conceptual/ManPages_iPhoneOS/man2/fsync.2.html) and [Linux fsync manual](https://man7.org/linux/man-pages/man2/fsync.2.html). Use local filesystems with reliable positioned writes, independent root regions, advisory locks, atomic hard-link creation and durable flushes. All participants must respect the lock and leave a live file and its path alone. No network-filesystem guarantees are made. The tests exercise process death and simulated I/O errors. They cannot establish physical power-loss behavior on devices that lose flushed writes or damage unrelated regions.

Open checks both root headers and validates the highest generation first. Root and manifest checksums, versions, descriptor ordering, byte bounds, row totals, segment checksums, NULL representation and key statistics are checked before rows are exposed. A damaged candidate allows fallback to the other complete root. If both manifests validate, their generations must be consecutive, their block sizes and schemas equal and the older descriptor list an exact prefix of the newer one. Added segments must follow the prior manifest. A conflict returns `TEAL_CORRUPT` and leaves the file untouched. Damage confined to an inactive manifest sets the recovery warning on the complete newer generation. If neither works, opening fails with `TEAL_CORRUPT`. An incompatible version or schema, allocation failure or physical read error stops recovery. There is no search through arbitrary file bytes for an alternate manifest.

Before an append, Teal refuses to extend a changed active root, a changed manifest or a file truncated below the committed end. These checks do not revalidate old payloads during every append. External mutation while the database is open remains unsupported.

A recovered snapshot sets `recovered=1`. The CLI warns on stderr. `tail_bytes` counts bytes after the selected manifest at open, including incomplete appends. A valid tail-free database reports zero. A writable reopen can append after ignored bytes, leaving them unreachable. Preserve a copy before further writes when diagnosing damage. Compaction is the way to reclaim unreferenced bytes.

An error before root I/O leaves the preceding generation authoritative. A failure during root publication, the final flush or directory synchronization can produce `TEAL_COMMIT_UNKNOWN`. The handle then refuses further writes. Close and reopen, inspect the generation and verify the intended rows before deciding whether to retry. Blind retries can duplicate a batch.

## Binary layout

All multibyte fields use little-endian order. Signed integers use two's-complement bits. CRCs are standard reflected CRC-32 as used by zlib. These checks detect accidental damage and provide no authentication.

| Region | Location | Fields at byte offsets |
| --- | --- | --- |
| Root | 4,096 bytes each at 0 and 4,096 | 0 magic `TEALROOT`, 8 format u32, 12 schema u32, 16 generation u64, 24 manifest offset u64, 32 manifest length u64, 40 manifest CRC u32, 44–4091 zero, 4092 CRC of the first 4092 bytes |
| Manifest | Variable, starts at or after 8,192 | 0 magic `TEALMAN1`, 8 format u32, 12 schema u32, 16 generation u64, 24 rows u64, 32 block rows u64, 40 segment count u64, 48 first descriptor |
| Descriptor | 40 bytes per live segment | 0 payload offset u64, 8 rows u32, 12 text bytes u32, 16 minimum key i64, 24 maximum key i64, 32 has-key u32, 36 payload CRC u32 |
| Payload | Before its manifest | For each column in schema order, a validity bitmap of ceil(rows / 8) bytes followed by one 64-bit slot per row. TEXT adds a final byte area. Bit 0 marks the first row of each byte. One means valid. NULL slots and unused bits are zero. |

Format 1 has schema 1 (BIGINT). Its original 64-bit row count always has a zero high word within the row limit. Format 2 uses that word for the text byte count, zero for other types. Both root and manifest identify the same format and schema. The magic strings and all descriptor sizes stay unchanged.

| Format | Schema | Amount slot |
| --- | --- | --- |
| 1 | 1 BIGINT | Signed 64-bit integer |
| 2 | 2 DOUBLE | Finite binary64 bits. Encode either zero as 0. For negative nonzero values, flip all bits except the sign bit. |
| 2 | 3 BOOLEAN | 0 or 1 |
| 2 | 4 TEXT | Unsigned UTF-8 byte length. The concatenated bytes follow all amount slots in row order, without terminators. |
| 2 | 5 DATE | Signed days from 1970-01-01 |
| 2 | 6 TIMESTAMP | Signed UTC microseconds from 1970-01-01 |

For TEXT, the validity bit distinguishes NULL from the empty string. The sum of lengths must equal the text byte count. Each value is limited to 1 MiB and each segment to 64 MiB of text. The segment CRC covers both columns and the complete byte area. The reader validates encoding, date bounds, finite canonical numbers, validity bits and lengths before exposing the snapshot. In memory, each immutable block owns its text. Extending a partial block copies the retained strings so an older pinned snapshot can be released independently.

Odd generations use the first root. Generation zero is invalid. Empty databases have no segments. A segment with no valid keys stores zero for both extrema and has-key. Segments never span a batch boundary. The loader builds the regular logical block index while checking segment statistics. Appends reuse previous index entries and extend the tail as needed. Physical segment counts and logical block counts can differ.

Limits are 16,777,216 total rows, 1,048,576 live segments, 1 to 131,072 rows per block and signed 64-bit file offsets. The CLI selects 16,384 rows per block. Earlier manifests and uncommitted tails may occupy gaps between successive live segments.

## Verification

`make storage-contract` uses a [Python decoder and recovery driver](../tests/storage_test.py) and a [separate test executable](../tests/storage_fault.c). The latter can stop during a write or return a simulated failure. Production builds have no externally selectable fault stages. The harness reads a frozen M4 file, verifies byte-for-byte writer compatibility and exercises conflicting histories with valid CRCs. It kills the writer with SIGKILL in 17 BIGINT and eight TEXT cases, including after success, and reopens the actual files. It checks every truncation point in the latest batch and manifest, corrupt roots, stale schemas, invalid offsets with fresh CRCs, shared segment damage, short writes, exclusive locks and compaction. The [C suite](../tests/storage_test.c) exercises snapshot lifetimes and readers overlapping a writer. The [typed tests](../tests/schema_test.py) also check all format-2 types, incompatible appends and damaged text with recomputed checksums. See [storage benchmark](../bench/storage.py) for the separate timing harness.

## Multi-table catalogs

The optional C adapter and [language packages](COMPATIBILITY.md#choosing-a-client) support a versioned `.tdb` directory. The `.teal` and `.tpack` formats above are unchanged. Use `duckdb_open("records.tdb", &db)` or the corresponding language connection. A fresh catalog requires a nonexistent directory and an existing parent. The directory must stay dedicated to Teal. The reader verifies file headers, lengths, table and revision identities, column types, field values and checksums before accepting a snapshot.

### Layout and publication

[The storage implementation](../compat/duckdb/tables/durable.c) uses little-endian integers and length-prefixed frames of up to 65,536 payload bytes with CRC-32 checksums. A `TDB1DATA` segment contains one immutable table revision, a typed schema, row count and values. NULL markers precede values. Counted strings may include zero bytes. A `TDB1ROOT` manifest records the generation, revision counter, complete list of segment IDs and scalar macros. File registrations, handles, indexes, prepared statements and settings are transient.

1. Acquire an advisory lock on the directory for the database lifetime. A writer takes an exclusive lock. Read-only opens take shared locks. Within a database, a transaction retains its snapshot and privately stages changes to table versions.
2. Under the catalog write lock, validate the whole write set against the current table revisions. Assemble a candidate catalog without changing live pointers. Serialize each changed table to a temporary file, sync its contents and rename it to its segment name. Sync the directory before publishing a manifest.
3. Write and sync the complete new manifest, then atomically rename it to the inactive slot, `catalog.0` or `catalog.1`. Sync the directory, replace the in-memory catalog and report success. File sync uses the same primitive as native storage, including F_FULLFSYNC on macOS. Creation also syncs the parent directory.
4. Retain segments referenced by either manifest. A successful CHECKPOINT outside a transaction rotates the current catalog into the other slot. Obsolete segments can then be deleted. Existing readers keep their old rows in memory until their snapshots end.

### Recovery and scope

A crash before the manifest switch leaves the old generation. After the switch and before directory sync, the outcome of a commit without an acknowledgment is uncertain. Reopen before retrying. A failed publication sync disables further writes on that handle. Once the commit returns success the required syncs have completed. These guarantees assume a local filesystem and storage stack that honor the locks, rename and sync operations. Fault injection and SIGKILL exercise process failures. No physical power-loss tests were run.

On writable reopen Teal verifies the manifest history, restores complete tables and collects abandoned temporary files and unreferenced segments. Writable open rejects inconsistent roots and damaged active segments. A read-only open can fall back to an older valid generation. This can lose recent changes after media corruption. Preserve the originals and compare with a backup. Damage shared by both generations may prevent any recovery. A fresh directory interrupted before the first valid manifest can be unusable.

The format is experimental. The implementation rewrites each modified table on commit. Plan for the extra disk space and for memory to hold tables alongside private versions. Use explicit transactions to batch many writes. Avoid backing up a live directory file by file. The [recovery tests](../tests/transactions/durability.py) check the failure boundaries.
