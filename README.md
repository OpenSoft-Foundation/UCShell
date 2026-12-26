# UCShell

UCShell is maintained as a separate repository for its shell and filesystem
implementation. Point `UCSHELL_DIR` at any checkout of it.

## Contents

- `kernel/shell.c` — UCS user-mode shell (prompt `ucs> `), including the
  `ata read <lba> <sectors>` command that reads disk sectors via the ATA driver.
  Commands that are not builtins are resolved as `/bin/<command>` (or an
  explicit path containing `/`) and executed through `user_exec_path()` as
  static ELF64 ring-3 binaries. The shell dispatches the optional `pkgman`
  command when the separate `pkgman` module is compiled into the image.
- `kernel/fs.c` — hierarchical filesystem on the system data partition (reads
  directory blocks and file content from real disk sectors through
  `ata_read`, supports paths such as `/bin/bash`, and `fs_read_file()` reads a
  whole file into a heap buffer).
- `kernel/include/ucs/shell.h`, `kernel/include/ucs/fs.h` — shell and
  filesystem interface headers.

The kernel core (`kernel/kernel.c`, drivers, mm, lib, arch, etc.) lives in the
UCS repo and is compiled alongside these sources; see the UCS Makefile for how
to build.

## Notes

- The real filesystem is written recursively by `tools/mkfs.py` into the
  image's system partition. The standard UCS image stores system binaries in
  `/bin` (for example `/bin/bash`). Run
  `make image MOONSHINE_DIR=... KADAVAR_DIR=... PKGMAN_DIR=...` then rebuild
  with `make test` from the UCS repo.
