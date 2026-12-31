# FH4 exception tables

clang only writes the old FH3 tables for C++ exceptions. FH4 holds the same data in about a third of the space, which makes `dxgi.dll` about 68 KB smaller.

- `link.py` runs in place of `lld-link`. It links once, converts the object file LTO made and links again.
- `convert.py` rewrites the tables. It stops when the object doesn't look like what clang 23.1 writes.
- `check.py` reads the tables of the finished DLL.

`XSCAL_FH4=OFF ./build.sh` builds without it.
