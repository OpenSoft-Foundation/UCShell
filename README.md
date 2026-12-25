# UCShell

UCShell is maintained as a separate repository for its shell and filesystem
implementation. Point `UCSHELL_DIR` at any checkout of it.

## Contents

- `kernel/shell.c` — UCS user-mode shell (prompt `ucs> `), including the
  `ata read <lba> <sectors>` command that reads disk sectors via the ATA driver.
- `kernel/fs.c` — virtual filesystem on the system data partition (reads directory
  entries and file content from real disk sectors through `ata_read`).
- `kernel/include/ucs/shell.h`, `kernel/include/ucs/fs.h` — shell and filesystem
  interface headers.

The kernel core (`kernel/kernel.c`, drivers, mm, lib, arch, etc.) lives in the
UCS repo and is compiled alongside these sources; see the UCS Makefile for how
to build.

## Notes

- The real filesystem is written by `tools/mkfs.py` into the image's system
  partition (LBA 106). Run `make image MOONSHINE_DIR=... KADAVAR_DIR=...`
  then rebuild with `make test` from the UCS repo.
