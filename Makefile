# Source builds use the project's FTLC if installed, otherwise ftlc on PATH.
# Explicit FTLC=/path/to/ftlc takes precedence. Host tools have their own target.
LOCAL_FTLC := .tools/ftlc-0.5.11/bin/ftlc
FTLC ?= $(if $(wildcard $(LOCAL_FTLC)),$(LOCAL_FTLC),ftlc)
HOST_CC ?= cc
HOST_CXX ?= c++
OUT := build
PYTHON ?= python3
BENCH_PYTHON ?= $(if $(wildcard $(OUT)/duckdb-env/bin/python),$(OUT)/duckdb-env/bin/python,$(PYTHON))
FLAGS := -std=c17 -Iinclude -Isrc -Wall -Wextra -Werror
OPT ?= -O3
# The saved-plan runtime omits both SQL frontends. The CLI omits the C adapter.
RANGE   := src/range/range.c src/range/types.c
INPUT   := src/io/input.c src/io/checksum.c
PARQUET := src/io/parquet.c src/io/pages.c
STORAGE := src/storage/storage.c src/storage/snapshot.c
TEMP    := src/io/disk_join.c src/io/file.c
SQL     := $(RANGE) $(addprefix src/range/,sql.c expr.c rows.c join.c spill.c) $(TEMP)
ENGINE  := $(SQL) $(INPUT) $(PARQUET) src/range/stream.c
DISK    := $(RANGE) $(INPUT) $(STORAGE) src/io/file.c
NATIVE  := $(SQL) $(INPUT) $(STORAGE)
DUCKFILE := src/duckfile/reader.c src/duckfile/scan.c src/duckfile/decode.c
CATALOG := $(DUCKFILE) src/catalog/catalog.c src/exec/numeric.c src/catalog/program.c \
           $(addprefix src/exec/,sort.c group.c aggregate.c reduce.c window.c run.c query.c parallel.c) src/catalog/arrow.c
RUNTIME := $(RANGE) $(INPUT) $(STORAGE) $(TEMP) $(PARQUET) $(CATALOG)
COMPILER := src/catalog/compile.c src/catalog/expressions.c src/catalog/joins.c
AGENT := $(addprefix src/agent/,request.c inputs.c output.c query.c session.c rules.c export.c receipt.c digest.c)
APP := src/cli/main.c src/cli/commands.c src/cli/catalog_cli.c src/cli/agent.c $(AGENT)
CLI_SRC := $(ENGINE) $(STORAGE) $(CATALOG) $(COMPILER) $(APP)
AGENT_SRC := $(RUNTIME) $(COMPILER) $(AGENT)
HEADERS := $(wildcard include/*.h src/*.h src/*/*.h)

DC_DIR := compat/duckdb
DC_IMPL := $(addprefix $(DC_DIR)/,vector/windows.c vector/order.c tables/dictionary.c \
           vector/arithmetic.c vector/plan.c vector/batch.c vector/fuse.c vector/chain.c vector/cost.c \
           vector/ordered.c vector/predicate.c tables/columns.c database.c tables/transaction.c \
           tables/durable.c tables/mutation.c statement.c prepared.c execute.c tables/import.c \
           appender.c result.c)
DC_SRC := $(RUNTIME) $(COMPILER) $(DC_IMPL)
DC_INC := -I$(DC_DIR)
DC_HEADERS := $(HEADERS) $(wildcard $(DC_DIR)/*.h $(DC_DIR)/*/*.h)

.PHONY: all runtime doctor bootstrap headers package help clean
all: $(OUT)/auk
runtime: $(OUT)/auk-runtime
bootstrap:
	@sh tools/bootstrap.sh

doctor:
	@command -v "$(FTLC)" >/dev/null 2>&1 || { echo 'FTLC unavailable. Run make bootstrap or provide FTLC=/path/to/ftlc.' >&2; exit 1; }
	@"$(FTLC)" --version
	@uname -sm

$(OUT):
	@mkdir -p $(OUT)

# One invocation per executable. Shared prerequisites give FTLC and host tests the same sources.
CORE_TESTS := range catalog external sql rows join storage stream typed schema
API_TESTS := client columns batch numeric text order analytics relations
API_BENCH := duckdb batch numeric text order analytics
CORE_BINS := $(addsuffix -test,$(CORE_TESTS))
API_BINS := $(addprefix duckdb-,$(API_TESTS))
BENCH_BINS := $(addprefix bench-,$(addsuffix -api,$(API_BENCH)))
FT_PROGRAMS := auk agent-policy auk-runtime $(CORE_BINS) storage-fault range-bench readers files storage-write \
               open-direct open-sql growth conformance-probe duckdb-example duckdb-appender \
               $(API_BINS) duckdb-lifetime $(BENCH_BINS) bench-appender-api text-memory \
               tpch-client session-test catalog-fault concurrent bench-transactions duckfile-client
FT_TARGETS := $(addprefix $(OUT)/,$(FT_PROGRAMS))
HOST_TARGETS := $(addprefix $(OUT)/,$(addsuffix -host,$(CORE_TESTS) $(API_BINS) session))

.PHONY: $(FT_TARGETS) $(HOST_TARGETS)
$(FT_TARGETS): | $(OUT)
	@"$(FTLC)" $(FLAGS) $(OPT) $(DC_INC) $(DEFINES) -o $@ $^
$(HOST_TARGETS): | $(OUT)
	@"$(HOST_CC)" $(FLAGS) -O2 -pthread $(DC_INC) -o $@ $^ -lm

$(OUT)/auk $(OUT)/agent-policy: DEFINES := -DAUK_AGENT
$(OUT)/agent-policy: $(AGENT_SRC) tests/agent/policy.c
$(OUT)/auk: $(CLI_SRC)
$(OUT)/auk-runtime: $(RUNTIME) src/cli/catalog_cli.c
$(OUT)/auk-runtime: DEFINES := -DAUK_RUNTIME
$(OUT)/storage-fault $(OUT)/catalog-fault: DEFINES := -DAUK_STORAGE_TEST
$(OUT)/storage-fault: $(DISK) tests/storage_fault.c
$(OUT)/catalog-fault: $(DC_SRC) tests/transactions/durability.c
$(OUT)/concurrent: $(DC_SRC) tests/transactions/concurrent.c
$(OUT)/conformance-probe: $(RUNTIME) $(COMPILER) tests/conformance/probe.c
$(OUT)/duckdb-example: $(DC_SRC) examples/duckdb_client.c
$(OUT)/duckdb-appender: $(DC_SRC) examples/duckdb_appender.c
$(OUT)/duckdb-lifetime: $(DC_SRC) tests/duckdb_api/lifetime.c
$(OUT)/duckfile-client: $(DC_SRC) tests/duckfile/client.c
$(OUT)/session-test $(OUT)/session-host: $(DC_SRC) tests/transactions/session.c
$(OUT)/range-test $(OUT)/range-host: $(RANGE) tests/range_test.c
$(OUT)/catalog-test $(OUT)/catalog-host: $(RUNTIME) $(COMPILER) tests/catalog_test.c
$(OUT)/external-test $(OUT)/external-host: $(RUNTIME) tests/external_test.c
$(OUT)/storage-test $(OUT)/storage-host: $(NATIVE) tests/storage_test.c
$(OUT)/rows-test $(OUT)/rows-host: $(SQL) tests/rows_test.c
$(OUT)/sql-test $(OUT)/sql-host: $(ENGINE) tests/sql_test.c
$(OUT)/join-test $(OUT)/join-host: $(ENGINE) tests/join_test.c
$(OUT)/stream-test $(OUT)/stream-host: $(ENGINE) tests/stream_test.c
$(OUT)/typed-test $(OUT)/typed-host: $(ENGINE) $(STORAGE) tests/typed_test.c
$(OUT)/schema-test $(OUT)/schema-host: $(ENGINE) $(STORAGE) tests/schema_test.c
$(addprefix $(OUT)/,$(API_BINS)): $(OUT)/duckdb-%: $(DC_SRC) tests/duckdb_api/%.c
$(addprefix $(OUT)/,$(addsuffix -host,$(API_BINS))): $(OUT)/duckdb-%-host: $(DC_SRC) tests/duckdb_api/%.c

$(OUT)/range-bench: $(SQL) bench/range.c
$(OUT)/readers: $(SQL) bench/readers.c
$(OUT)/files: $(ENGINE) bench/files.c
$(OUT)/storage-write: $(DISK) bench/storage.c
$(OUT)/open-direct: $(DISK) bench/open.c
$(OUT)/open-direct: DEFINES := -DAUK_DIRECT
$(OUT)/open-sql: $(DISK) src/range/sql.c src/range/expr.c bench/open.c
$(OUT)/growth: $(DISK) bench/growth.c
$(OUT)/text-memory: $(DC_SRC) bench/text_memory.c
$(OUT)/tpch-client: $(DC_SRC) bench/tpch_client.c
$(OUT)/bench-transactions: $(DC_SRC) bench/transactions.c

.PHONY: check test portable ubsan fixtures demo size sql-contract catalog-contract storage-contract
check: doctor agent-test test demo fixtures sql-contract storage-contract conformance-test duckdb-api-test duckfile-test transaction-stress durability-test size
ubsan:
	@$(MAKE) OUT=$(OUT)/ubsan OPT="-O0 -g -fsanitize=undefined -fno-sanitize-recover=undefined" \
	    test agent-test sql-contract storage-contract duckdb-api-test duckfile-test transaction-stress durability-test
.PHONY: duckfile-test duckfile-reference duckfile-upstream duckfile-tpch
duckfile-test: $(OUT)/auk $(OUT)/auk-runtime $(OUT)/duckfile-client
	@$(PYTHON) -B tests/duckfile/check.py $^
	@$(PYTHON) -B tests/duckfile/checkpoints.py $(OUT)/auk
duckfile-reference: $(OUT)/auk
	@$(BENCH_PYTHON) -B tests/duckfile/reference.py $<
duckfile-upstream: $(OUT)/conformance-probe
	@$(BENCH_PYTHON) -B tests/duckfile/upstream.py $<
duckfile-tpch: $(OUT)/auk
	@$(BENCH_PYTHON) -B tests/duckfile/tpch_read.py $<

test: $(addprefix $(OUT)/,$(CORE_BINS))
	@$(call run_core,test)
portable: $(HOST_TARGETS)
	@$(OUT)/session-host
	@set -e; for suite in $(API_BINS); do $(OUT)/$$suite-host; done
	@$(call run_core,host)

define run_core
set -e; for suite in range catalog external rows join; do $(OUT)/$$suite-$(1); done; \
$(OUT)/sql-$(1) $(OUT)/sql-$(1).csv; $(OUT)/storage-$(1) $(OUT); \
$(OUT)/stream-$(1) $(OUT)/stream$(if $(filter host,$(1)),-host).csv; \
$(OUT)/typed-$(1) $(OUT)/typed$(if $(filter host,$(1)),-host).csv; \
$(OUT)/schema-$(1) $(OUT)/schema-$(1).auk
endef

demo: $(OUT)/auk
	@$< demo
	@$< demo --no-prune
size: $(OUT)/auk
	@wc -c $<
fixtures:
	@$(PYTHON) -B tests/sql_contract.py --self-test
sql-contract: $(OUT)/auk catalog-contract
	@set -e; for suite in sql_contract cli_test rows_test m3_test stream_test expressions_test schema_test; do \
	    $(PYTHON) -B tests/$$suite.py $<; done
catalog-contract: $(OUT)/auk $(OUT)/auk-runtime
	@set -e; for suite in catalog_test compatibility_test analytics_test relations_test; do \
	    $(PYTHON) -B tests/$$suite.py $^; done
storage-contract: $(OUT)/auk $(OUT)/storage-fault
	@$(PYTHON) -B tests/storage_test.py $^

.PHONY: agent-test agent-reference agent-lib bench-agent bench-session agent-sanitize
AGENT_SAN := $(FLAGS) -pthread -DAUK_AGENT -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined
agent-sanitize: | $(OUT)
	@mkdir -p $(OUT)/agent-sanitize
	@"$(HOST_CC)" $(AGENT_SAN) -o $(OUT)/agent-sanitize/auk $(CLI_SRC) -lm
	@"$(HOST_CC)" $(AGENT_SAN) -o $(OUT)/agent-sanitize/agent-policy $(AGENT_SRC) tests/agent/policy.c -lm
	@cd $(OUT)/agent-sanitize && ./agent-policy
	@$(PYTHON) -B tests/agent/contract.py $(OUT)/agent-sanitize/auk
	@$(PYTHON) -B tests/agent/session.py $(OUT)/agent-sanitize/auk
	@$(PYTHON) -B tests/agent/receipts.py $(OUT)/agent-sanitize/auk
	@"$(HOST_CC)" $(FLAGS) -pthread -DAUK_RUNTIME -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -o $(OUT)/agent-sanitize/auk-runtime $(RUNTIME) src/cli/catalog_cli.c -lm
	@$(PYTHON) -B tests/agent/plans.py $(OUT)/agent-sanitize/auk $(OUT)/agent-sanitize/auk-runtime
bench-session: $(OUT)/auk
	@$(PYTHON) -B bench/session.py $<
bench-agent: $(OUT)/auk
	@$(PYTHON) -B bench/agent.py $<
agent-test: $(OUT)/auk $(OUT)/agent-policy $(OUT)/auk-runtime
	@cd $(OUT) && ./agent-policy
	@$(PYTHON) -B tests/agent/contract.py $(OUT)/auk
	@$(PYTHON) -B tests/agent/session.py $(OUT)/auk
	@$(PYTHON) -B tests/agent/receipts.py $(OUT)/auk
	@$(PYTHON) -B tests/agent/plans.py $(OUT)/auk $(OUT)/auk-runtime
agent-reference: $(OUT)/auk agent-lib
	@$(BENCH_PYTHON) -B tests/agent/digest.py $(OUT)/libauk_agent.so
	@$(BENCH_PYTHON) -B tests/agent/contract.py $(OUT)/auk --reference
	@$(BENCH_PYTHON) -B tests/agent/session.py $(OUT)/auk --reference
	@$(BENCH_PYTHON) -B tests/agent/receipts.py $(OUT)/auk --reference
agent-lib: | $(OUT)
	@"$(HOST_CC)" $(FLAGS) -O2 -pthread -DAUK_AGENT -fPIC -shared -o $(OUT)/libauk_agent.so $(AGENT_SRC) -lm

headers: | $(OUT)
	@"$(HOST_CXX)" -I include -std=c++17 -Wall -Wextra -Werror -fsyntax-only tests/public_headers.cc
	@"$(HOST_CXX)" -I$(DC_DIR) -std=c++17 -Wall -Wextra -Werror -x c++ -fsyntax-only $(DC_DIR)/auk_duckdb.h

.PHONY: conformance-test conformance interchange profiles $(OUT)/catalog-api.so
$(OUT)/catalog-api.so: $(RUNTIME) $(COMPILER) $(HEADERS) | $(OUT)
	@"$(HOST_CC)" $(FLAGS) -O2 -pthread -fPIC -shared -o $@ $(filter %.c,$^) -lm
interchange: $(OUT)/auk $(OUT)/catalog-api.so
	@$(BENCH_PYTHON) -B tests/interchange.py $^
profiles: $(OUT)/auk
	@$(BENCH_PYTHON) -B tests/profiles.py $<
conformance-test:
	@$(PYTHON) -B tests/conformance/test_runner.py

conformance: conformance-test $(OUT)/conformance-probe
	@status=0; \
	$(BENCH_PYTHON) -B tests/conformance/runner.py --probe ./$(OUT)/conformance-probe --profile native --out $(OUT)/conformance || status=1; \
	$(BENCH_PYTHON) -B tests/conformance/runner.py --probe ./$(OUT)/conformance-probe --profile duckdb --out $(OUT)/conformance/duckdb || status=1; \
	exit $$status

# FTLC programs consume the adapter sources directly. A separate host compiler
# produces conventional PIC objects for already compiled C and C++ clients.
DC_OBJ := $(patsubst %.c,$(OUT)/compat/%.o,$(DC_SRC))
DC_LIB := $(OUT)/compat/libauk_duckdb
ifeq ($(shell uname -s),Darwin)
DC_SHARED := $(DC_LIB).dylib
# Discard unreachable private engine functions while retaining the public C API.
DC_LINK := -dynamiclib -Wl,-dead_strip -Wl,-install_name,@rpath/libauk_duckdb.dylib
else
DC_SHARED := $(DC_LIB).so
DC_LINK := -shared -Wl,-soname,libauk_duckdb.so
endif

$(OUT)/compat/%.o: %.c $(DC_HEADERS)
	@mkdir -p $(@D)
	@"$(HOST_CC)" $(FLAGS) $(DC_INC) -O2 -fPIC -fvisibility=hidden -pthread -c $< -o $@

$(DC_LIB).a: $(DC_OBJ)
	@$(AR) rcs $@.tmp $(DC_OBJ)
	@mv $@.tmp $@
$(DC_SHARED): $(DC_OBJ) Makefile
	@"$(HOST_CC)" $(DC_LINK) -o $@ $(DC_OBJ) -pthread -lm

.PHONY: duckdb-libs duckdb-compat duckdb-reference duckdb-upstream
duckdb-libs: $(DC_LIB).a $(DC_SHARED)

.PHONY: transaction-test
transaction-test: duckdb-libs session-test transaction-stress transaction-allocations
	@$(BENCH_PYTHON) -B tests/transactions/runner.py $(DC_SHARED)

duckdb-upstream: duckdb-libs
	@"$(HOST_CXX)" -std=c++17 -Wall -Wextra -Werror -I$(DC_DIR) tests/duckdb_api/upstream.cc $(DC_LIB).a -pthread -lm -o $(OUT)/duckdb-upstream
	@./$(OUT)/duckdb-upstream

duckdb-compat: duckdb-libs duckdb-upstream duckdb-example duckdb-appender duckdb-api-test

duckdb-reference: duckdb-compat
	@HOST_CC="$(HOST_CC)" HOST_CXX="$(HOST_CXX)" $(BENCH_PYTHON) -B tests/duckdb_api/compare.py $(OUT) $(DC_SHARED)

.PHONY: duckdb-example duckdb-appender duckdb-api-test session-test durability-test transaction-stress
duckdb-example duckdb-appender session-test: %: $(OUT)/%
	@$<
duckdb-api-test: $(OUT)/auk $(OUT)/duckdb-lifetime $(addprefix $(OUT)/,$(API_BINS)) session-test
	@set -e; for suite in $(API_BINS); do $(OUT)/$$suite; done
	@$(PYTHON) -B tests/duckdb_api/files.py $< $(OUT)/duckdb-lifetime
durability-test: $(OUT)/catalog-fault
	@$(PYTHON) -B tests/transactions/durability.py $<
transaction-stress: $(OUT)/concurrent
	@$<

SAN_CC = "$(HOST_CC)" $(FLAGS) -O1 -g -fno-omit-frame-pointer -pthread $(DC_INC) \
         -fsanitize=address,undefined -fno-sanitize-recover=all
.PHONY: import-sanitize transaction-sanitize
import-sanitize: $(OUT)/auk
	@$(SAN_CC) -o $(OUT)/import-san $(DC_SRC) tests/duckdb_api/lifetime.c -lm
	@$(PYTHON) -B tests/duckdb_api/files.py $< $(OUT)/import-san

transaction-sanitize: | $(OUT)
	@$(SAN_CC) -o $(OUT)/session-san $(DC_SRC) tests/transactions/session.c -lm
	@./$(OUT)/session-san
	@$(SAN_CC) -DAUK_STORAGE_TEST -o $(OUT)/catalog-fault-san $(DC_SRC) tests/transactions/durability.c -lm
	@$(PYTHON) -B tests/transactions/durability.py ./$(OUT)/catalog-fault-san
	@"$(HOST_CC)" $(FLAGS) -O1 -g -pthread $(DC_INC) -fsanitize=thread -o $(OUT)/concurrent-tsan $(DC_SRC) tests/transactions/concurrent.c -lm
	@./$(OUT)/concurrent-tsan

.PHONY: transaction-allocations
transaction-allocations: | $(OUT)
	@"$(HOST_CC)" $(FLAGS) -O1 -pthread $(DC_INC) -Dmalloc=test_malloc -Dcalloc=test_calloc -Drealloc=test_realloc -o $(OUT)/allocation-test $(DC_SRC) tests/transactions/allocations.c -lm
	@./$(OUT)/allocation-test

.PHONY: bench bench-sql bench-readers bench-files bench-growth bench-storage compare bench-stream \
        bench-spill bench-disk-join bench-preview bench-analytics bench-text-memory bench-transactions $(OUT)/measure
bench bench-sql: $(OUT)/range-bench
	@$< $(if $(filter bench-sql,$@),--sql)
bench-readers: $(OUT)/readers
	@$<
bench-text-memory: $(OUT)/text-memory
	@$<
bench-growth: $(OUT)/growth
	@$< $(OUT)
bench-storage: $(OUT)/storage-write $(OUT)/open-direct $(OUT)/open-sql
	@$(PYTHON) -B bench/storage.py $(OUT)
bench-files: $(OUT)/files
	@HOST_CC="$(HOST_CC)" $(BENCH_PYTHON) -B bench/files.py $<
compare: $(OUT)/readers
	@HOST_CC="$(HOST_CC)" $(BENCH_PYTHON) -B bench/compare.py --out $(OUT)
$(OUT)/measure: bench/measure.c | $(OUT)
	@"$(HOST_CC)" $(FLAGS) -O2 -o $@ $<
bench-stream: $(OUT)/auk $(OUT)/measure
	@$(BENCH_PYTHON) -B bench/stream.py $< --meter $(OUT)/measure $(if $(BASELINE),--baseline "$(BASELINE)")
bench-spill bench-disk-join bench-analytics: $(OUT)/auk $(OUT)/measure
	@$(PYTHON) -B bench/$(subst -,_,$(@:bench-%=%)).py $^
bench-preview: $(OUT)/auk $(OUT)/auk-runtime $(OUT)/measure
	@$(PYTHON) -B bench/preview.py $^
bench-transactions: $(OUT)/bench-transactions
	@$<
	@$(PYTHON) -c 'import tempfile,subprocess; d=tempfile.TemporaryDirectory(); subprocess.run(["$<", d.name+"/bench.aukdb"], check=True); d.cleanup()'

API_CALLS ?= 200
BATCH_CALLS ?= 20
NUMERIC_CALLS ?= 20
TEXT_CALLS ?= 20
ORDER_CALLS ?= 10
ANALYTICS_CALLS ?= 10
APPENDER_CALLS ?= 4
API_TRIALS ?= 3
calls.duckdb = $(API_CALLS)
calls.batch = $(BATCH_CALLS)
calls.numeric = $(NUMERIC_CALLS)
calls.text = $(TEXT_CALLS)
calls.order = $(ORDER_CALLS)
calls.analytics = $(ANALYTICS_CALLS)
calls.appender = $(APPENDER_CALLS)
COMPARE_API = HOST_CC="$(HOST_CC)" $(BENCH_PYTHON) -B bench/compare_api.py $(OUT) $(DC_SHARED)
$(addprefix $(OUT)/,$(BENCH_BINS) bench-appender-api): $(OUT)/bench-%-api: $(DC_SRC) bench/%_api.c
$(addprefix $(OUT)/,$(BENCH_BINS) bench-appender-api): DEFINES = -DAUK_API_CALLS=$(calls.$(patsubst bench-%-api,%,$(@F)))
API_COMPARISONS := $(BENCH_BINS:bench-%=compare-%)
.PHONY: $(BENCH_BINS) $(API_COMPARISONS) compare-suite compare-appender
$(BENCH_BINS): %: $(OUT)/%
	@$< $(if $(filter-out bench-duckdb-api,$@),1)
$(API_COMPARISONS): compare-%-api: duckdb-libs $(OUT)/bench-%-api
	@$(COMPARE_API) $(if $(filter-out duckdb,$*),--$*) --samples $(calls.$*)
compare-appender: duckdb-libs $(OUT)/bench-appender-api
	@$(COMPARE_API) --appender --trials $(API_TRIALS) --samples $(APPENDER_CALLS)
compare-suite: duckdb-libs $(addprefix $(OUT)/,$(BENCH_BINS))
	@$(COMPARE_API) --trials $(API_TRIALS) --suite $(foreach b,$(API_BENCH),$(calls.$(b)))

TPCH_SCALE ?= 0.01
TPCH_TRIALS ?= 3
TPCH_CALLS ?= 3
TPCH_MEMORY ?= 2048MiB
TPCH_FLAGS ?=
.PHONY: tpch-setup tpch-check bench-tpch bench-tpch-joins
TPCH = HOST_CC="$(HOST_CC)" $(BENCH_PYTHON) -B bench/tpch.py $(OUT) $(DC_SHARED)
TPCH_OPTIONS = --scale $(TPCH_SCALE) --trials $(TPCH_TRIALS) --samples $(TPCH_CALLS) --memory $(TPCH_MEMORY) $(TPCH_FLAGS)
tpch-setup:
	@$(BENCH_PYTHON) -B bench/tpch.py --install
tpch-check: duckdb-libs $(OUT)/tpch-client
	@$(TPCH) --scale 0.001 --samples 0 --trials 1 --no-prune
bench-tpch: duckdb-libs $(OUT)/tpch-client
	@$(TPCH) $(TPCH_OPTIONS)
bench-tpch-joins: duckdb-libs $(OUT)/tpch-client
	@set -e; for query in 5 9 10; do $(TPCH) $(TPCH_OPTIONS) --query $$query; done

BIND_PYTHON ?= $(if $(wildcard $(OUT)/bind-env/bin/python),$(OUT)/bind-env/bin/python,$(PYTHON))
.PHONY: python-package python-test node-package node-test bindings-test
python-package:
	@$(PYTHON) -B tools/bindings.py $(OUT) python $(DC_SRC) $(AGENT) $(DC_HEADERS)
	@$(BIND_PYTHON) -m build --no-isolation --outdir $(abspath $(OUT))/packages $(OUT)/bindings/python

node-package:
	@$(PYTHON) -B tools/bindings.py $(OUT) node $(DC_SRC) $(AGENT) $(DC_HEADERS)
	@mkdir -p $(OUT)/packages
	@cd $(OUT)/bindings/node && npm pack --silent --pack-destination ../../packages
python-test: python-package
	@$(BIND_PYTHON) -B tests/bindings/install.py $(OUT) python
node-test: node-package
	@$(PYTHON) -B tests/bindings/install.py $(OUT) node
bindings-test: python-test node-test duckdb-libs
	@$(BIND_PYTHON) -B tests/bindings/install.py $(OUT) cross $(DC_SHARED)

# Optional browser build. Keep emcc and the browser test dependencies out of native builds.
LOCAL_EMCC := .tools/emsdk-auk/upstream/emscripten/emcc
EMCC ?= $(if $(wildcard $(LOCAL_EMCC)),$(LOCAL_EMCC),emcc)
EM_CONFIG_TOOL ?= $(if $(findstring /,$(EMCC)),$(dir $(EMCC)))em-config
WASM_FLAGS ?= -O3 -msimd128 -flto
WASM_DIR := $(OUT)/wasm
WASM_JS := bindings/wasm/index.mjs bindings/wasm/batch.mjs bindings/wasm/worker.mjs bindings/wasm/files.mjs
WASM_COLUMNS := $(addprefix $(DC_DIR)/,database.c tables/columns.c tables/dictionary.c vector/predicate.c)
.PHONY: wasm wasm-threads wasm-scripts wasm-test wasm-ubsan bench-wasm package-wasm
wasm-scripts:
	@mkdir -p $(WASM_DIR)
	@cp $(WASM_JS) $(WASM_DIR)/
# Keep heap growth for browser inputs of unknown size. The JS bridge refreshes
# its views after allocations and copies every batch out of shared memory.
wasm-threads: WASM_PARALLEL := -pthread -Wno-error=pthreads-mem-growth -sPTHREAD_POOL_SIZE=3 -sPTHREAD_POOL_SIZE_STRICT=2
# The wasm32 ABI gives __int128 accumulators 16-byte alignment. The default
# emcc allocator only guarantees 8, including for heap-allocated contexts.
wasm wasm-threads: wasm-scripts
	@"$(EMCC)" $(FLAGS) $(DC_INC) $(WASM_FLAGS) $(WASM_PARALLEL) --no-entry -sMODULARIZE -sENVIRONMENT=worker \
	    -sMALLOC=mimalloc -sALLOW_MEMORY_GROWTH -sSTACK_SIZE=8MB -sSTACK_OVERFLOW_CHECK=2 -sABORTING_MALLOC=0 \
	    -sEXPORTED_FUNCTIONS=_malloc,_free -sEXPORTED_RUNTIME_METHODS=FS,UTF8ToString,HEAPU8 \
	    -sFORCE_FILESYSTEM -o $(WASM_DIR)/$(if $(WASM_PARALLEL),threads,engine).mjs \
	    $(RUNTIME) $(COMPILER) $(WASM_COLUMNS) bindings/wasm/bridge.c
wasm-test bench-wasm: wasm wasm-threads
	@PYTHON="$(PYTHON)" node tests/wasm/browser.cjs $(WASM_DIR) $(if $(filter bench-wasm,$@),--bench)
wasm-ubsan:
	@NODE_PATH="$(abspath $(OUT)/wasm-test/node_modules):$$NODE_PATH" $(MAKE) OUT=$(OUT)/wasm-ubsan \
	    WASM_FLAGS="-O1 -g1 -msimd128 -fsanitize=undefined -fno-sanitize-recover=undefined" wasm-test
package-wasm: wasm-test
	@mkdir -p $(OUT)/packages
	@cp LICENSE bindings/wasm/README.md bindings/wasm/index.d.mts $(WASM_DIR)/
	@version=$$(awk -F'"' '/^#define AUK_VERSION /{print $$2}' include/auk.h) && test -n "$$version" && \
	    sed "s/\"VERSION\"/\"$$version\"/" bindings/wasm/package.json > $(WASM_DIR)/package.json
	@sdk=$$("$(EM_CONFIG_TOOL)" EMSCRIPTEN_ROOT) && \
	    cat "$$sdk/LICENSE" "$$sdk/system/lib/libc/musl/COPYRIGHT" "$$sdk/system/lib/mimalloc/LICENSE" \
	    "$$sdk/system/lib/compiler-rt/LICENSE.TXT" > $(WASM_DIR)/NOTICE.txt
	@cd $(WASM_DIR) && npm pack --silent --pack-destination ../packages

# Browser SQL playground (playground/README.md). Frontend dependencies stay in
# playground/node_modules and never enter the native build.
PLAYGROUND_ENV = AUK_WASM_DIR="$(abspath $(WASM_DIR))" AUK_PLAYGROUND_OUT="$(abspath $(OUT)/playground)"
.PHONY: playground playground-deps playground-dev playground-serve playground-test
playground/node_modules/.package-lock.json: playground/package.json
	@cd playground && npm ci --no-fund --no-audit
playground-deps: playground/node_modules/.package-lock.json
playground: wasm wasm-threads playground-deps
	@cd playground && $(PLAYGROUND_ENV) npm run --silent build
playground-dev: wasm wasm-threads playground-deps
	@cd playground && $(PLAYGROUND_ENV) npm run --silent dev
playground-serve: playground
	@cd playground && node scripts/serve.mjs --dir "$(abspath $(OUT)/playground)" $(if $(ISOLATE),--isolate)
playground-test: playground
	@cd playground && $(PLAYGROUND_ENV) npx playwright test

package:
	@$(MAKE) OUT=$(OUT)/release OPT=-Os all runtime
	@$(PYTHON) -B tools/package.py $(OUT)/release

.PHONY: package-duckdb
package-duckdb: duckdb-libs $(OUT)/auk
	@HOST_CC="$(HOST_CC)" $(PYTHON) -B tools/package_duckdb.py $(OUT) $(DC_SHARED)

clean:
	@rm -rf build

# The command table in README.md is also the help index.
help:
	@sed -En '/^\| `make /{s/\[([^]]+)\]\([^)]*\)/\1/g;s/`//g;p;}' README.md | \
	    awk -F'|' '{printf "%-30s %s\n", $$2, $$3}'
