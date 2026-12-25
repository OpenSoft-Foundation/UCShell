#include <ucs/fs.h>
#include <ucs/console.h>
#include <ucs/string.h>
#include <ucs/kprintf.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <moonshine/bootinfo.h>

#include <ucs/ata.h>
#include <ucs/heap.h>

#define FS_PATH_MAX 256
#define FS_NAME_LEN 20
#define FS_ENTRY_SIZE 32
#define FS_ENTRIES_PER_SECTOR (512 / FS_ENTRY_SIZE)  // 16
#define FS_FILE_READ_MAX (16u * 1024u * 1024u)
#define FS_ROOT_SECTOR 0u

/* On-disk directory entry (32 bytes, 16 per 512-byte sector):
 *   name[20]: null-terminated single-component name (e.g. "bin", "bash")
 *   type:    'd' for directory, 'f' for file
 *   pad[3]:  zero padding for alignment
 *   start_sector: relative to fs_system_lba (absolute LBA = fs_system_lba + start_sector)
 *   size_bytes: file size in bytes (0 for directories)
 *
 * A directory block uses the same format. The root directory is always
 * sector 0 of the system partition; for type 'd' entries, start_sector points
 * at the child directory's block.
 */
struct fs_dir_entry {
    char name[FS_NAME_LEN];
    uint8_t  type;
    uint8_t  pad[3];
    uint32_t start_sector;
    uint32_t size_bytes;
};

static char current_dir[FS_PATH_MAX] = "/";

/* System partition start LBA (set by fs_init, default 130). */
uint32_t fs_system_lba = 130;

/* Read one 512-byte sector from the system partition into buf.
 * sector_offset is relative to the system partition's start LBA. */
static bool fs_read_sector(uint32_t sector_offset, uint8_t *buf)
{
    uint32_t lba = fs_system_lba + sector_offset;
    return ata_read(lba, 1, buf) != false;
}

/* Parse a directory block (512 bytes = 16 entries of 32 bytes each).
 * Returns number of valid entries found. */
static int fs_parse_dir_block(const uint8_t *block, struct fs_dir_entry *entries, int max_entries)
{
    int count = 0;
    for (int i = 0; i < FS_ENTRIES_PER_SECTOR && count < max_entries; i++) {
        const struct fs_dir_entry *e = (const struct fs_dir_entry *)(block + i * FS_ENTRY_SIZE);
        bool has_name = false;
        for (int j = 0; j < FS_NAME_LEN; j++) {
            if (e->name[j] != '\0') { has_name = true; break; }
        }
        if (!has_name) continue;
        if (count < max_entries) {
            entries[count] = *e;
            entries[count].name[FS_NAME_LEN - 1] = '\0';
        }
        count++;
    }
    return count;
}

/* Read a directory block at a partition-relative sector. */
static int fs_read_dir_block(uint32_t block_sector,
                             struct fs_dir_entry *entries,
                             int max_entries)
{
    uint8_t buf[512];
    if (!fs_read_sector(block_sector, buf)) return -1;
    return fs_parse_dir_block(buf, entries, max_entries);
}

/* Get system partition LBA from Moonshine bootinfo if available,
 * otherwise use default of 130 (first non-kernel MBR partition). */
void fs_init(void)
{
    fs_system_lba = 130;   /* default */

    /* Try to read bootinfo passed by Moonshine at 0x5000 */
    extern const struct moonshine_bootinfo *kernel_bootinfo(void);
    const struct moonshine_bootinfo *bi = kernel_bootinfo();
    if (bi != NULL) {
        uint32_t i;
        for (i = 0; i < MOONSHINE_PARTITIONS_MAX; i++) {
            if (bi->partitions[i].start_lba != 0xFFFFFFFFu) {
                if (bi->partitions[i].flags & 0x04) { /* MOONSHINE_PART_SYSTEM */
                    fs_system_lba = bi->partitions[i].start_lba;
                    kprintf("fs: system partition at LBA %u\n", fs_system_lba);
                    break;
                }
            }
        }
    }

    /* Fallback: detect system partition from MBR if bootinfo didn't provide.
     * The first non-kernel partition (kernel starts at LBA 33) is the system. */
    if (fs_system_lba == 130) {
        uint8_t mbr[512];
        if (ata_read(0, 1, mbr) != false) {
            for (int i = 0; i < 4; i++) {
                uint32_t off = 446 + 16 * i;
                uint32_t s = *((uint32_t *)(mbr + off + 8));  /* start LBA */
                if (s != 0 && s != 0xFFFFFFFF && s != 33) {
                    fs_system_lba = s;
                    kprintf("fs: system partition at LBA %u (from MBR)\n", fs_system_lba);
                    break;
                }
            }
        }
    }

    if (fs_system_lba == 130) {
        kprintf("fs: using default system partition LBA 130\n");
    } else {
        kprintf("fs: system partition at LBA %u\n", fs_system_lba);
    }
}

/* Resolve `path` against `base` into `out` (size out_size).
 * Handles absolute paths, relative paths, "." and "..", and
 * duplicate/trailing slashes. Returns 0 on success. */
static int fs_resolve(const char *base, const char *path,
                      char *out, size_t out_size)
{
    size_t olen = 0;
    const char *p = path;

    if (!p || !p[0])
        p = ".";

    if (p[0] == '/') {
        out[olen++] = '/';
        p++;
    } else if (base && base[0]) {
        size_t blen = strlen(base);
        if (blen >= out_size)
            return -1;
        memcpy(out, base, blen);
        olen = blen;
        if (olen == 0 || out[olen - 1] != '/')
            out[olen++] = '/';
    } else {
        out[olen++] = '/';
    }

    while (*p) {
        while (*p == '/')
            p++;
        if (!*p)
            break;

        const char *start = p;
        while (*p && *p != '/')
            p++;
        size_t len = (size_t)(p - start);

        if (len == 1 && start[0] == '.')
            continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
            if (olen > 1) {
                olen--;
                while (olen > 1 && out[olen - 1] != '/')
                    olen--;
            }
            if (olen == 0)
                out[olen++] = '/';
            continue;
        }

        if (olen > 1 && out[olen - 1] != '/')
            out[olen++] = '/';
        if (olen + len >= out_size)
            return -1;
        memcpy(out + olen, start, len);
        olen += len;
    }

    while (olen > 1 && out[olen - 1] == '/')
        olen--;
    if (olen == 0) {
        out[olen++] = '/';
    }
    out[olen] = '\0';
    return 0;
}

/* Current working directory ("/" after boot). */
const char *fs_cwd(void)
{
    return current_dir;
}

/* Read the next component from a canonical path.
 * Returns 1 with a component, 0 at the end, or -1 if too long. */
static int fs_next_component(const char **cursor, char *component,
                             size_t component_size)
{
    const char *p = *cursor;

    while (*p == '/')
        p++;
    if (!*p) {
        *cursor = p;
        return 0;
    }

    const char *start = p;
    while (*p && *p != '/')
        p++;
    size_t len = (size_t)(p - start);
    if (len >= component_size) {
        *cursor = p;
        return -1;
    }

    memcpy(component, start, len);
    component[len] = '\0';
    *cursor = p;
    return 1;
}

/* Find one entry by single-component name inside a directory block. */
static int fs_find_in_dir(uint32_t dir_sector, const char *name,
                          struct fs_dir_entry *out)
{
    struct fs_dir_entry entries[FS_ENTRIES_PER_SECTOR];
    int count = fs_read_dir_block(dir_sector, entries, FS_ENTRIES_PER_SECTOR);
    if (count < 0)
        return -1;

    for (int i = 0; i < count && i < FS_ENTRIES_PER_SECTOR; i++) {
        if (entries[i].name[0] &&
            strcmp(entries[i].name, name) == 0) {
            if (out)
                *out = entries[i];
            return 0;
        }
    }
    return -1;
}

/* Resolve a path to a directory block, relative to the current directory. */
static int fs_resolve_dir_path(const char *path, uint32_t *out_sector)
{
    char canonical[FS_PATH_MAX];
    if (fs_resolve(current_dir, path, canonical, sizeof(canonical)) != 0)
        return -1;

    uint32_t sector = FS_ROOT_SECTOR;
    const char *cursor = canonical;
    char component[FS_NAME_LEN];

    for (;;) {
        int r = fs_next_component(&cursor, component, sizeof(component));
        if (r < 0)
            return -1;
        if (r == 0)
            break;

        struct fs_dir_entry entry;
        if (fs_find_in_dir(sector, component, &entry) != 0)
            return -1;
        if (entry.type != 'd')
            return -1;
        sector = entry.start_sector;
    }

    if (out_sector)
        *out_sector = sector;
    return 0;
}

/* Resolve a path to a file or directory entry, relative to the cwd. */
static int fs_resolve_entry(const char *path, struct fs_dir_entry *out)
{
    char canonical[FS_PATH_MAX];
    if (fs_resolve(current_dir, path, canonical, sizeof(canonical)) != 0)
        return -1;

    uint32_t sector = FS_ROOT_SECTOR;
    const char *cursor = canonical;
    char component[FS_NAME_LEN];
    struct fs_dir_entry current;
    bool found = false;

    for (;;) {
        int r = fs_next_component(&cursor, component, sizeof(component));
        if (r < 0)
            return -1;
        if (r == 0)
            break;

        if (found) {
            if (current.type != 'd')
                return -1;
            sector = current.start_sector;
        }

        if (fs_find_in_dir(sector, component, &current) != 0)
            return -1;
        found = true;
    }

    if (!found)
        return -1;
    if (out)
        *out = current;
    return 0;
}

/* Change directory on the real disk. */
int fs_cd(const char *path)
{
    const char *target = (path && path[0]) ? path : "/";
    char canonical[FS_PATH_MAX];

    if (fs_resolve(current_dir, target, canonical, sizeof(canonical)) != 0)
        return -1;
    if (fs_resolve_dir_path(target, NULL) != 0)
        return -1;

    memcpy(current_dir, canonical, strlen(canonical) + 1);
    return 0;
}

/* List directory entries on the real disk. */
void fs_list_dir(const char *path)
{
    const char *target = (path && path[0]) ? path : ".";
    uint32_t sector;

    if (fs_resolve_dir_path(target, &sector) != 0) {
        kprintf("ls: %s: no such directory\n", target);
        return;
    }

    struct fs_dir_entry entries[FS_ENTRIES_PER_SECTOR];
    int count = fs_read_dir_block(sector, entries, FS_ENTRIES_PER_SECTOR);
    if (count < 0) {
        kprintf("ls: read error\n");
        return;
    }

    for (int i = 0; i < count && i < FS_ENTRIES_PER_SECTOR; i++) {
        if (entries[i].name[0]) {
            kprintf("%c %s\n", entries[i].type, entries[i].name);
        }
    }
}

/* Look up an entry by path on the real disk.
 * Returns 0 if the path exists (including "/"), -1 otherwise. */
int fs_lookup(const char *path)
{
    if (!path || !path[0])
        return -1;

    char canonical[FS_PATH_MAX];
    if (fs_resolve(current_dir, path, canonical, sizeof(canonical)) != 0)
        return -1;
    if (strcmp(canonical, "/") == 0)
        return 0;

    return fs_resolve_entry(path, NULL) == 0 ? 0 : -1;
}

/* Print file contents via cat. Returns 0 on success, -1 if not a file. */
int fs_cat(const char *path)
{
    if (!path || !path[0])
        return -1;

    struct fs_dir_entry entry;
    if (fs_resolve_entry(path, &entry) != 0)
        return -1;
    if (entry.type != 'f')
        return -1;

    uint32_t sectors = (entry.size_bytes + 511u) / 512u;
    uint8_t buf[512];
    uint32_t remaining = entry.size_bytes;

    for (uint32_t i = 0; i < sectors; i++) {
        if (!fs_read_sector(entry.start_sector + i, buf)) {
            kprintf("cat: read error\n");
            return -1;
        }
        uint32_t chunk = remaining < 512u ? remaining : 512u;
        /* Print as text (NUL bytes print nothing) */
        for (uint32_t j = 0; j < chunk; j++) {
            if (buf[j] == '\0') continue;
            console_putc(buf[j]);
        }
        remaining -= chunk;
    }

    console_putc('\n');
    return 0;
}

int fs_read_file(const char *path, void **data, size_t *size)
{
    if (!data || !size)
        return -1;
    *data = NULL;
    *size = 0;
    if (!path || !path[0])
        return -1;

    struct fs_dir_entry entry;
    if (fs_resolve_entry(path, &entry) != 0 || entry.type != 'f')
        return -1;
    if (entry.size_bytes > FS_FILE_READ_MAX)
        return -1;

    size_t alloc_size = (size_t)entry.size_bytes + 1;
    uint8_t *buf = kmalloc(alloc_size ? alloc_size : 1);
    if (!buf)
        return -1;

    uint8_t sector[512];
    uint32_t sectors = (entry.size_bytes + 511u) / 512u;
    size_t done = 0;
    for (uint32_t i = 0; i < sectors; i++) {
        if (!fs_read_sector(entry.start_sector + i, sector)) {
            kfree(buf);
            return -1;
        }
        size_t chunk = (size_t)entry.size_bytes - done;
        if (chunk > sizeof(sector))
            chunk = sizeof(sector);
        memcpy(buf + done, sector, chunk);
        done += chunk;
    }
    buf[entry.size_bytes] = '\0';

    *data = buf;
    *size = (size_t)entry.size_bytes;
    return 0;
}
