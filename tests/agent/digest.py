"""Check the receipt fingerprints against the standard library on byte boundaries."""
import ctypes as c
import hashlib
import sys
from pathlib import Path

digest = c.CDLL(str(Path(sys.argv[1]).resolve())).ag_sha
digest.argtypes = [c.c_void_p, c.c_size_t, c.c_char_p]
digest.restype = None
for size in [*range(256), 65536, 1000000]:
    data = (bytes(range(256)) * ((size + 255) // 256))[:size]
    result = c.create_string_buffer(65)
    digest(data, len(data), result)
    assert result.value.decode() == hashlib.sha256(data).hexdigest(), size
print("258 receipt digest vectors matched hashlib")
