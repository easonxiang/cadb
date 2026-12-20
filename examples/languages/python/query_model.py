#!/usr/bin/env python3
import ctypes
import os

library_path = os.environ["CADB_SAMPLE_LIBRARY"]
cadb = ctypes.CDLL(library_path)
query_model = cadb.cadb_sample_query_model
query_model.argtypes = (
    ctypes.c_char_p,
    ctypes.c_uint16,
    ctypes.POINTER(ctypes.c_char),
    ctypes.c_size_t,
)
query_model.restype = ctypes.c_int32

output = ctypes.create_string_buffer(256)
status = query_model(b"192.168.1.80", 5555, output, len(output))
if status != 0:
    raise RuntimeError(f"cadb error: {status}")
print(output.value.decode("utf-8"))
