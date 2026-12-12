/*
 * EX-word host filesystem mirror
 *
 * The XD-A8500 firmware keeps its user volumes (\\drv0, \\data0) on NAND
 * behind a proprietary FTL and file system.  Without a NAND dump there is
 * nothing to mount, so this adapter answers the firmware's own file API
 * (open/read/write/seek/size/close, find first/next/close) from host
 * directories instead, much like the clemu host storage does, but inside the
 * machine model and with no debugger attached.
 *
 * How it works: the ROM is RAM backed.  The first bytes of each hooked
 * function are replaced by a 12 byte stub which loads a word from a device
 * register, one per hook, and jumps to it.  The device runs the call on the
 * host (reading the guest registers) and returns either the address of a
 * bare "rts" (call handled, result in r0) or the address of an untouched
 * copy of the original function (call not ours: \\sys0, \\crd0, bad handle).
 *
 * This is file-API level, not NAND emulation, and the hook table is specific
 * to the XD-A8500 ROM build it was written for (it is checked at start-up).
 *
 * Copyright (c) 2026 ExQlem contributors
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/bswap.h"
#include "qemu/log.h"
#include "qemu/units.h"
#include "system/memory.h"
#include "hw/core/cpu.h"
#include "cpu.h"
#include "exword_fsmirror.h"

#include <glib/gstdio.h>

#define FSM_MMIO_BASE 0x04ce0000
#define FSM_MMIO_VADDR 0xa4ce0000u /* the same, through P2 (uncached) */
#define FSM_SHADOW_BASE 0x0e000000
#define FSM_SHADOW_VADDR 0x8e000000u
#define FSM_WIN_START 0x35000u /* ROM window copied for pass-through */
#define FSM_WIN_END 0x42000u
#define FSM_RET_OFF (FSM_WIN_END - FSM_WIN_START)
#define FSM_SHADOW_SIZE 0x10000

#define FS_ERR (-1)
#define FS_ERR_ARG (-2)
#define FS_NO_MORE (-16)

#define MAX_FILES 128
#define MAX_SEARCH 32
#define HANDLE_BASE 0x70000000u

typedef enum {
    K_SUCCESS, /* NAND health / volume checks: report success */
    K_OPEN,
    K_FIND_FIRST,
    K_FIND_NEXT,
    K_FIND_CLOSE,
    K_READ,
    K_WRITE,
    K_SEEK,
    K_SIZE,
    K_CLOSE,
} HookKind;

typedef struct {
    uint32_t rom_off; /* function entry, physical */
    HookKind kind;
    uint64_t sig; /* first 8 bytes of the function in the supported ROM */
    const char *name;
} Hook;

static const Hook hooks[] = {
    {0x3594e, K_SUCCESS, 0x4f227ff0bf6764f3ull, "nand_check_a"},
    {0x35c6c, K_SUCCESS, 0x2fb62fc62fd62fe6ull, "nand_check_b"},
    {0x40ec4, K_SUCCESS, 0x2fe64f227ffcd37eull, "nand_check_c"},
    {0x3d1a4, K_SUCCESS, 0x4f227ff01f512f42ull, "sysram_check"},
    {0x40490, K_OPEN, 0x2fe64f227ff41f51ull, "File_Open"},
    {0x4025c, K_FIND_FIRST, 0x2fd62fe64f227ff0ull, "File_FindFirst"},
    {0x40370, K_FIND_NEXT, 0x2fe64f227ff41f62ull, "File_FindNext"},
    {0x40404, K_FIND_CLOSE, 0x2fe64f227ffc4411ull, "File_FindClose"},
    {0x4058c, K_READ, 0x2fe64f227ff01f73ull, "File_Read"},
    {0x40630, K_WRITE, 0x2fe64f227ff41f62ull, "File_Write"},
    {0x4075c, K_SEEK, 0x2fe64f227ff81f51ull, "File_Seek"},
    {0x408a8, K_SIZE, 0x2fe64f227ffc4411ull, "File_Size"},
    {0x40934, K_CLOSE, 0x2fe64f227ffc4411ull, "File_Close"},
};

/* Second ROM revision, verified against the supplied NOR dump. */
static const Hook hooks_alt[] = {
    {0x35eda, K_SUCCESS, 0x4f227ff0bf6764f3ull, "nand_check_a"},
    {0x361e2, K_SUCCESS, 0x2fb62fc62fd62fe6ull, "nand_check_b"},
    {0x418a8, K_SUCCESS, 0x2fe64f227ffc2f42ull, "nand_check_c"},
    {0x3d4de, K_SUCCESS, 0x4f227ff01f512f42ull, "sysram_check"},
    {0x40be8, K_OPEN, 0x2fe64f22937d3f3cull, "File_Open"},
    {0x408f2, K_FIND_FIRST, 0x2fc62fd62fe64f22ull, "File_FindFirst"},
    {0x40a6c, K_FIND_NEXT, 0x2fd62fe64f227ff4ull, "File_FindNext"},
    {0x40b12, K_FIND_CLOSE, 0x2fe64f227ffc4411ull, "File_FindClose"},
    {0x40d3e, K_READ, 0x2fd62fe64f227ff0ull, "File_Read"},
    {0x40f7e, K_WRITE, 0x2fd62fe64f227ff0ull, "File_Write"},
    {0x41028, K_SEEK, 0x2fe64f227ff81f51ull, "File_Seek"},
    {0x4119c, K_SIZE, 0x2fe64f227ffc4411ull, "File_Size"},
    {0x41238, K_CLOSE, 0x2fe64f227ffc4411ull, "File_Close"},
};

typedef struct {
    uint32_t handle;
    int fd;
} FsmFile;

typedef struct {
    uint32_t handle;
    GPtrArray *paths; /* remaining entries, full host paths */
    guint next;
} Search;

typedef struct {
    MemoryRegion mmio, shadow;
    const Hook *hooks;
    char *dir, *overlay;
    uint32_t ret_stub; /* guest address of "rts; nop" */
    uint32_t next_handle;
    FsmFile files[MAX_FILES];
    Search searches[MAX_SEARCH];
    bool trace;
    bool addin_compat;
} FsMirror;

#define TRACE(f, ...)                                                                              \
    do {                                                                                           \
        if ((f)->trace) {                                                                          \
            qemu_log_mask(LOG_UNIMP, "fsmirror: " __VA_ARGS__);                                    \
        }                                                                                          \
    } while (0)

/* ---- guest access ------------------------------------------------- */

static char *guest_string(CPUState *cs, uint32_t addr)
{
    GString *s = g_string_new(NULL);
    uint8_t c;

    while (s->len < 255) {
        if (cpu_memory_rw_debug(cs, addr + s->len, &c, 1, false) < 0 || c == 0) {
            break;
        }
        g_string_append_c(s, c);
    }
    return g_string_free(s, false);
}

static void guest_write(CPUState *cs, uint32_t addr, const void *buf, size_t len)
{
    if (len) {
        cpu_memory_rw_debug(cs, addr, (void *)buf, len, true);
    }
}

static void guest_put32(CPUState *cs, uint32_t addr, uint32_t v)
{
    uint8_t b[4];

    stl_be_p(b, v);
    guest_write(cs, addr, b, 4);
}

/* ---- paths -------------------------------------------------------- */

/* "\\drv0\a\b.dat" -> {"DRV0","a","b.dat"}; NULL if not drv0/data0 */
static char **parse_path(const char *path)
{
    g_autofree char *tmp = g_strdelimit(g_strdup(path), "/", '\\');
    gchar **raw = g_strsplit(tmp, "\\", -1);
    GPtrArray *out = g_ptr_array_new();

    for (int i = 0; raw[i]; i++) {
        if (!raw[i][0]) {
            continue;
        }
        if (!strcmp(raw[i], ".") || !strcmp(raw[i], "..")) {
            g_ptr_array_free(out, true);
            g_strfreev(raw);
            return NULL;
        }
        g_ptr_array_add(out, g_strdup(raw[i]));
    }
    g_strfreev(raw);
    if (out->len == 0 || (g_ascii_strcasecmp(g_ptr_array_index(out, 0), "drv0") &&
                          g_ascii_strcasecmp(g_ptr_array_index(out, 0), "data0"))) {
        g_ptr_array_free(out, true);
        return NULL;
    }
    {
        char *vol = g_ascii_strup(g_ptr_array_index(out, 0), -1);

        g_free(g_ptr_array_index(out, 0));
        out->pdata[0] = vol;
    }
    g_ptr_array_add(out, NULL);
    return (char **)g_ptr_array_free(out, false);
}

/* Join @parts under @root, matching each component case-insensitively. */
static char *resolve_ci(const char *root, char **parts, int n)
{
    char *cur = g_strdup(root);

    for (int i = 0; i < n; i++) {
        char *hit = NULL;

        if (g_file_test(cur, G_FILE_TEST_IS_DIR)) {
            GDir *d = g_dir_open(cur, 0, NULL);
            const char *e;

            while (d && (e = g_dir_read_name(d))) {
                if (!g_ascii_strcasecmp(e, parts[i])) {
                    hit = g_strdup(e);
                    break;
                }
            }
            if (d) {
                g_dir_close(d);
            }
        }
        char *next = g_build_filename(cur, hit ? hit : parts[i], NULL);

        g_free(hit);
        g_free(cur);
        cur = next;
    }
    return cur;
}

static void host_paths(FsMirror *f, char **parts, int n, char **src, char **ovl)
{
    *src = resolve_ci(f->dir, parts, n);
    *ovl = resolve_ci(f->overlay, parts, n);
}

/* The second ROM keeps its launch registry separately from adminieu.inf.
 * Populate only an empty registry, and only from real, validated host add-ins.
 * The five-character stem layout is the verified d0xxxxx form. This is a
 * compatibility bridge, not an implementation of Casio's installer. */
#define ADDIN_REGISTRY 0x8c722018u
#define ADDIN_RECORD_SIZE 0xe6
#define ADDIN_MAX_RECORDS 100
#define ADDIN_INDEX_RECORD_SIZE 0xb4

static void register_host_addins(FsMirror *f, CPUState *cs, const char *index_path)
{
    uint8_t first[10], row[ADDIN_INDEX_RECORD_SIZE];
    g_autofree uint8_t *table = g_malloc0(ADDIN_RECORD_SIZE * ADDIN_MAX_RECORDS);
    unsigned n = 0;
    int fd;

    if (cpu_memory_rw_debug(cs, ADDIN_REGISTRY, first, sizeof(first), false) < 0 ||
        !((lduw_be_p(first) == 0 && first[2] == 0) || lduw_be_p(first) == 0xffff)) {
        return;
    }
    fd = g_open(index_path, O_RDONLY | O_BINARY, 0);
    if (fd < 0) {
        return;
    }
    for (unsigned scanned = 0; scanned < ADDIN_MAX_RECORDS && n < ADDIN_MAX_RECORDS - 1;
         scanned++) {
        char stem[6], *parts[4];
        g_autofree char *file = NULL, *src = NULL, *ovl = NULL;
        uint8_t header[0x80], *rec;
        const uint8_t *end;
        size_t len;
        int image;
        bool valid = true, duplicate = false;

        if (read(fd, row, sizeof(row)) != sizeof(row)) {
            break;
        }
        end = memchr(row, 0, 6);
        if (!end || end == row) {
            continue;
        }
        len = end - row;
        for (size_t i = 0; i < len; i++) {
            if (!g_ascii_isalnum(row[i]) && row[i] != '_') {
                valid = false;
                break;
            }
            stem[i] = g_ascii_tolower(row[i]);
        }
        if (!valid) {
            continue;
        }
        stem[len] = 0;
        for (unsigned i = 0; i < n; i++) {
            if (!strcmp((char *)table + i * ADDIN_RECORD_SIZE + 4, stem)) {
                duplicate = true;
                break;
            }
        }
        if (duplicate) {
            continue;
        }
        file = g_strdup_printf("%s.d01", stem);
        parts[0] = "DRV0";
        parts[1] = stem;
        parts[2] = "_CONTENT";
        parts[3] = file;
        host_paths(f, parts, 4, &src, &ovl);
        image = g_open(g_file_test(ovl, G_FILE_TEST_IS_REGULAR) ? ovl : src,
                       O_RDONLY | O_BINARY, 0);
        if (image < 0) {
            continue;
        }
        valid = read(image, header, sizeof(header)) == sizeof(header) &&
                !memcmp(header, "CASIODICPLUGIN10", 16) && lduw_be_p(header + 0x22) == 0;
        close(image);
        if (!valid) {
            continue;
        }
        rec = table + n++ * ADDIN_RECORD_SIZE;
        stw_be_p(rec, 1); /* tested module type for external .d01 images */
        memcpy(rec + 2, "d0", 2);
        memcpy(rec + 4, stem, len);
        memcpy(rec + 10, file, strlen(file) + 1);
    }
    close(fd);
    if (!n) {
        return;
    }
    stw_be_p(table + n * ADDIN_RECORD_SIZE, 0xffff);
    if (cpu_memory_rw_debug(cs, ADDIN_REGISTRY, table,
                            n * ADDIN_RECORD_SIZE + 2, true) == 0) {
        TRACE(f, "registered %u host add-ins\n", n);
    }
}

/* ---- handle tables ------------------------------------------------ */

static uint32_t new_handle(FsMirror *f)
{
    return HANDLE_BASE + ++f->next_handle;
}

static FsmFile *find_file(FsMirror *f, uint32_t h)
{
    for (int i = 0; i < MAX_FILES; i++) {
        if (f->files[i].handle == h && h) {
            return &f->files[i];
        }
    }
    return NULL;
}

static Search *find_search(FsMirror *f, uint32_t h)
{
    for (int i = 0; i < MAX_SEARCH; i++) {
        if (f->searches[i].handle == h && h) {
            return &f->searches[i];
        }
    }
    return NULL;
}

static bool copy_file(const char *from, const char *to)
{
    g_autofree char *data = NULL;
    gsize len;

    return g_file_get_contents(from, &data, &len, NULL) && g_file_set_contents(to, data, len, NULL);
}

/* ---- the hooks ---------------------------------------------------- */

static void put_entry(CPUState *cs, uint32_t name_ptr, uint32_t info_ptr, const char *path)
{
    g_autofree char *base = g_path_get_basename(path);
    bool dir = g_file_test(path, G_FILE_TEST_IS_DIR);
    GStatBuf st;
    uint8_t info[20] = {0};

    guest_write(cs, name_ptr, base, strlen(base) + 1);
    stl_be_p(info, 20);
    stw_be_p(info + 4, dir ? 5 : 1);
    stw_be_p(info + 6, 0x4000);
    if (!dir && g_stat(path, &st) == 0) {
        stl_be_p(info + 8, st.st_size > UINT32_MAX ? UINT32_MAX : st.st_size);
    }
    info[12] = 0x20;
    info[13] = 9;
    info[14] = 1;
    info[15] = 1;
    guest_write(cs, info_ptr, info, sizeof(info));
}

static bool do_open(FsMirror *f, CPUState *cs, CPUSH4State *env)
{
    g_autofree char *path = guest_string(cs, env->gregs[4]);
    uint32_t mode = env->gregs[5];
    char **parts = parse_path(path);
    g_autofree char *src = NULL, *ovl = NULL;
    int fd = -1, slot = -1;
    bool addin_index;

    if (!parts) {
        return false;
    }
    addin_index = f->addin_compat && g_strv_length(parts) == 2 &&
                  !g_ascii_strcasecmp(parts[0], "DRV0") &&
                  !g_ascii_strcasecmp(parts[1], "adminieu.inf");
    host_paths(f, parts, g_strv_length(parts), &src, &ovl);
    g_strfreev(parts);
    for (int i = 0; i < MAX_FILES; i++) {
        if (!f->files[i].handle) {
            slot = i;
            break;
        }
    }
    if (mode & 6) {
        g_autofree char *odir = g_path_get_dirname(ovl);

        g_mkdir_with_parents(odir, 0755);
        if (mode & 4) {
            fd = g_open(ovl, O_RDWR | O_CREAT | O_TRUNC | O_BINARY, 0644);
        } else {
            if (!g_file_test(ovl, G_FILE_TEST_EXISTS) && g_file_test(src, G_FILE_TEST_IS_REGULAR)) {
                copy_file(src, ovl);
            }
            fd = g_open(ovl, O_RDWR | O_BINARY, 0);
        }
    } else {
        fd = g_open(g_file_test(ovl, G_FILE_TEST_EXISTS) ? ovl : src, O_RDONLY | O_BINARY, 0);
    }
    if (fd < 0 || slot < 0) {
        if (fd >= 0) {
            close(fd);
        }
        TRACE(f, "MISSING %s mode=%x\n", path, mode);
        env->gregs[0] = (uint32_t)FS_ERR;
        return true;
    }
    if (addin_index && !(mode & 4)) {
        register_host_addins(f, cs, g_file_test(ovl, G_FILE_TEST_EXISTS) ? ovl : src);
    }
    f->files[slot].handle = new_handle(f);
    f->files[slot].fd = fd;
    TRACE(f, "OPEN %s mode=%x -> %x\n", path, mode, f->files[slot].handle);
    env->gregs[0] = f->files[slot].handle;
    return true;
}

static gint cmp_names(gconstpointer a, gconstpointer b)
{
    g_autofree char *x = g_path_get_basename(*(char **)a);
    g_autofree char *y = g_path_get_basename(*(char **)b);

    return g_ascii_strcasecmp(x, y);
}

static void collect(GPtrArray *out, const char *dir, const char *pattern)
{
    GDir *d = g_dir_open(dir, 0, NULL);
    const char *e;
    g_autofree char *pat = g_ascii_strdown(pattern, -1);

    while (d && (e = g_dir_read_name(d))) {
        g_autofree char *low = g_ascii_strdown(e, -1);

        if (!g_pattern_match_simple(pat, low)) {
            continue;
        }
        for (guint i = 0; i < out->len; i++) { /* overlay hides source */
            g_autofree char *b = g_path_get_basename(g_ptr_array_index(out, i));

            if (!g_ascii_strcasecmp(b, e)) {
                g_ptr_array_remove_index(out, i);
                break;
            }
        }
        g_ptr_array_add(out, g_build_filename(dir, e, NULL));
    }
    if (d) {
        g_dir_close(d);
    }
}

static bool do_find_first(FsMirror *f, CPUState *cs, CPUSH4State *env)
{
    g_autofree char *path = guest_string(cs, env->gregs[4]);
    uint32_t out = env->gregs[5], name_ptr = env->gregs[6];
    uint32_t info_ptr = env->gregs[7];
    char **parts = parse_path(path);
    g_autofree char *src = NULL, *ovl = NULL;
    GPtrArray *list = g_ptr_array_new_with_free_func(g_free);
    int n, slot = -1;
    const char *pattern = "*";

    if (!parts) {
        g_ptr_array_free(list, true);
        return false;
    }
    n = g_strv_length(parts);
    if (n > 1) {
        pattern = parts[n - 1];
        n--;
    }
    host_paths(f, parts, n, &src, &ovl);
    collect(list, src, pattern);
    collect(list, ovl, pattern);
    g_ptr_array_sort(list, cmp_names);
    TRACE(f, "FIND %s -> %u\n", path, list->len);
    g_strfreev(parts);
    if (!list->len) {
        g_ptr_array_free(list, true);
        env->gregs[0] = (uint32_t)FS_NO_MORE;
        return true;
    }
    put_entry(cs, name_ptr, info_ptr, g_ptr_array_index(list, 0));
    for (int i = 0; i < MAX_SEARCH; i++) {
        if (!f->searches[i].handle) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        g_ptr_array_free(list, true);
        env->gregs[0] = (uint32_t)FS_ERR_ARG;
        return true;
    }
    f->searches[slot].handle = new_handle(f);
    f->searches[slot].paths = list;
    f->searches[slot].next = 1;
    guest_put32(cs, out, f->searches[slot].handle);
    env->gregs[0] = 0;
    return true;
}

static bool do_find_next(FsMirror *f, CPUState *cs, CPUSH4State *env)
{
    Search *s = find_search(f, env->gregs[4]);

    if (!s) {
        return false;
    }
    if (s->next >= s->paths->len) {
        env->gregs[0] = (uint32_t)FS_NO_MORE;
        return true;
    }
    put_entry(cs, env->gregs[5], env->gregs[6], g_ptr_array_index(s->paths, s->next++));
    env->gregs[0] = 0;
    return true;
}

static bool do_find_close(FsMirror *f, CPUSH4State *env)
{
    Search *s = find_search(f, env->gregs[4]);

    if (!s) {
        return false;
    }
    g_ptr_array_free(s->paths, true);
    memset(s, 0, sizeof(*s));
    env->gregs[0] = 0;
    return true;
}

static bool do_file(FsMirror *f, CPUState *cs, CPUSH4State *env, HookKind k)
{
    FsmFile *of = find_file(f, env->gregs[4]);
    uint32_t a5 = env->gregs[5], a6 = env->gregs[6], a7 = env->gregs[7];
    g_autofree uint8_t *buf = NULL;
    ssize_t n;

    if (!of) {
        return false;
    }
    switch (k) {
    case K_READ:
        if (a7 < 0x80000000u) {
            lseek(of->fd, a7, SEEK_SET);
        }
        buf = g_malloc(a6 ? a6 : 1);
        n = read(of->fd, buf, a6);
        if (n < 0) {
            n = 0;
        }
        guest_write(cs, a5, buf, n);
        env->gregs[0] = n;
        break;
    case K_WRITE:
        if (a6 > 64 * MiB) {
            env->gregs[0] = (uint32_t)FS_ERR_ARG;
            break;
        }
        buf = g_malloc(a6 ? a6 : 1);
        if (cpu_memory_rw_debug(cs, a5, buf, a6, false) < 0) {
            env->gregs[0] = (uint32_t)FS_ERR_ARG;
            break;
        }
        n = write(of->fd, buf, a6);
        env->gregs[0] = n < 0 ? (uint32_t)FS_ERR_ARG : (uint32_t)n;
        break;
    case K_SEEK:
        lseek(of->fd, a5, SEEK_SET);
        env->gregs[0] = 0;
        break;
    case K_SIZE: {
        off_t cur = lseek(of->fd, 0, SEEK_CUR);
        off_t end = lseek(of->fd, 0, SEEK_END);

        if (cur >= 0 && end >= 0) {
            lseek(of->fd, cur, SEEK_SET);
        }
        env->gregs[0] = end < 0 ? 0 : (end > UINT32_MAX ? UINT32_MAX : (uint32_t)end);
    } break;
    default: /* K_CLOSE */
        close(of->fd);
        memset(of, 0, sizeof(*of));
        env->gregs[0] = 0;
        break;
    }
    return true;
}

static bool run_hook(FsMirror *f, CPUState *cs, CPUSH4State *env, unsigned id)
{
    switch (f->hooks[id].kind) {
    case K_SUCCESS:
        env->gregs[0] = 0;
        return true;
    case K_OPEN:
        return do_open(f, cs, env);
    case K_FIND_FIRST:
        return do_find_first(f, cs, env);
    case K_FIND_NEXT:
        return do_find_next(f, cs, env);
    case K_FIND_CLOSE:
        return do_find_close(f, env);
    default:
        return do_file(f, cs, env, f->hooks[id].kind);
    }
}

/* ---- device ------------------------------------------------------- */

static uint64_t fsm_read(void *opaque, hwaddr off, unsigned size)
{
    FsMirror *f = opaque;
    unsigned id = off / 4;
    CPUState *cs = current_cpu;

    if (id >= ARRAY_SIZE(hooks) || !cs) {
        return f->ret_stub;
    }
    if (run_hook(f, cs, cpu_env(cs), id)) {
        return f->ret_stub;
    }
    return FSM_SHADOW_VADDR + (f->hooks[id].rom_off - FSM_WIN_START);
}

static void fsm_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
}

static const MemoryRegionOps fsm_ops = {
    .read = fsm_read,
    .write = fsm_write,
    .endianness = DEVICE_BIG_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/* ---- install ------------------------------------------------------ */

static void put16(uint8_t *p, uint16_t v)
{
    stw_be_p(p, v);
}

/*
 * 12 bytes at function entry A (2 byte aligned):
 *   mov.l @(disp,pc),r1 ; mov.l @r1,r1 ; jmp @r1 ; nop ; .long hook_address
 * The literal sits at the next 4 byte boundary at or after A+8.
 */
static void patch_stub(uint8_t *rom, uint32_t a, uint32_t literal)
{
    uint32_t lit = (a + 8 + 3) & ~3u;
    uint32_t base = (a + 4) & ~3u;

    put16(rom + a, 0xd100 | ((lit - base) / 4)); /* mov.l @(disp,pc),r1 */
    put16(rom + a + 2, 0x6112);                  /* mov.l @r1,r1 */
    put16(rom + a + 4, 0x412b);                  /* jmp @r1 */
    put16(rom + a + 6, 0x0009);                  /* nop */
    if (lit != a + 8) {
        put16(rom + a + 8, 0x0009);
    }
    stl_be_p(rom + lit, literal);
}

static bool profile_matches(const uint8_t *rom, const Hook *profile)
{
    for (unsigned i = 0; i < ARRAY_SIZE(hooks); i++) {
        if (ldq_be_p(rom + profile[i].rom_off) != profile[i].sig) {
            return false;
        }
    }
    return true;
}

/* Optional bring-up bypasses, not hardware emulation. Only the second
 * profile is supported. Check every original instruction before writing. */
static bool boot_compat(uint8_t *rom, Error **errp)
{
    static const struct { uint32_t off, expected; } checks[] = {
        {0x3d558, 0x4f227ff0}, {0x41734, 0x2fe64f22},
        {0x4179a, 0x2fe64f22}, {0x41b56, 0x4f227ffc},
    };
    if (lduw_be_p(rom + 0x20a80) != 0x001b) {
        error_setg(errp, "fsmirror: boot compatibility SLEEP signature mismatch");
        return false;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(checks); i++) {
        if (ldl_be_p(rom + checks[i].off) != checks[i].expected) {
            error_setg(errp, "fsmirror: boot compatibility signature mismatch at %x",
                       checks[i].off);
            return false;
        }
    }
    put16(rom + 0x20a80, 0x0009);
    for (unsigned i = 0; i < ARRAY_SIZE(checks); i++) {
        stl_be_p(rom + checks[i].off, 0x000be000);
    }
    return true;
}

bool exw_fsmirror_install(MemoryRegion *sysmem, uint8_t *rom, size_t rom_len, const char *dir,
                          const char *overlay, Error **errp)
{
    FsMirror *f;
    const Hook *profile;
    bool addin_compat = getenv("EXW_FSM_ADDIN_COMPAT") != NULL;
    uint8_t *sh;

    if (rom_len < FSM_WIN_END) {
        error_setg(errp, "fsmirror: ROM image too small");
        return false;
    }
    if (profile_matches(rom, hooks)) {
        profile = hooks;
    } else if (profile_matches(rom, hooks_alt)) {
        profile = hooks_alt;
    } else {
        error_setg(errp, "fsmirror: ROM does not match a supported hook profile");
        return false;
    }
    if (!g_file_test(dir, G_FILE_TEST_IS_DIR)) {
        error_setg(errp, "fsmirror: %s is not a directory", dir);
        return false;
    }
    if (addin_compat && (profile != hooks_alt || rom_len < 0x26271a ||
                         ldl_be_p(rom + 0x262716) != 0xa02a2122)) {
        error_setg(errp, "fsmirror: add-in compatibility requires the second ROM profile");
        return false;
    }
    if (getenv("EXW_FSM_BOOT_COMPAT")) {
        if (profile != hooks_alt) {
            error_setg(errp, "fsmirror: boot compatibility requires the second ROM profile");
            return false;
        }
        if (!boot_compat(rom, errp)) {
            return false;
        }
    }
    if (addin_compat) {
        /* Keep content categories 1/2 instead of remapping to text 3/4. */
        put16(rom + 0x262718, 0x0009);
    }
    f = g_new0(FsMirror, 1);
    f->hooks = profile;
    f->addin_compat = addin_compat;
    f->dir = g_strdup(dir);
    f->overlay = g_strdup(overlay);
    f->trace = getenv("EXW_FSM_TRACE") != NULL;
    g_mkdir_with_parents(f->overlay, 0755);
    f->ret_stub = FSM_SHADOW_VADDR + FSM_RET_OFF;

    memory_region_init_ram(&f->shadow, NULL, "exword.fsmirror.shadow", FSM_SHADOW_SIZE,
                           &error_fatal);
    memory_region_add_subregion(sysmem, FSM_SHADOW_BASE, &f->shadow);
    sh = memory_region_get_ram_ptr(&f->shadow);
    memcpy(sh, rom + FSM_WIN_START, FSM_WIN_END - FSM_WIN_START);
    put16(sh + FSM_RET_OFF, 0x000b);     /* rts */
    put16(sh + FSM_RET_OFF + 2, 0x0009); /* nop */

    memory_region_init_io(&f->mmio, NULL, &fsm_ops, f, "exword.fsmirror", 0x100);
    memory_region_add_subregion(sysmem, FSM_MMIO_BASE, &f->mmio);

    for (unsigned i = 0; i < ARRAY_SIZE(hooks); i++) {
        patch_stub(rom, profile[i].rom_off, FSM_MMIO_VADDR + 4 * i);
    }
    return true;
}
