#pragma once

#include <stddef.h>

/* UCShell filesystem interface.
 *
 * The system partition contains a tree of directory blocks and file data;
 * the root directory is sector 0 and directories may contain subdirectories
 * such as /bin. Navigation state (the current directory) lives here so that
 * the UCShell's `cd`, `ls` and `pwd` commands operate on the same view.
 */

void fs_init(void);

/* Current working directory ("/" after boot). */
const char *fs_cwd(void);

/* Change directory, Unix-style. Accepts absolute or relative paths,
 * "." and "..", and trailing slashes. Returns 0 on success, -1 if
 * path is not a directory on the disk. */
int fs_cd(const char *path);

/* List the entries directly inside the directory at `path`. With NULL
 * or ".", lists the current directory. */
void fs_list_dir(const char *path);

/* Look up a file or directory entry by path. Returns 0 if the path exists
 * (including "/"), or -1 if it is not found. */
int fs_lookup(const char *path);

/* Print the contents of file at `path`. Returns 0 on success, -1 if
 * path is not a regular file. */
int fs_cat(const char *path);

/* Read a regular file into a heap buffer (NUL-terminated for convenience).
 * On success returns 0, stores the kmalloc'd buffer in *data (free with
 * kfree) and the file's byte length in *size. Returns -1 if the path is not
 * a regular file, the file is too large, or the read fails. */
int fs_read_file(const char *path, void **data, size_t *size);
