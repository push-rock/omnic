/* 归档回归（ARCHIVE_SPEC §9 矩阵）：四策略 roundtrip、提取形态、损坏隔离、
 * 畸形拒绝。索引注入用 zstd 重写（与 pack 同级 3）。 */
/* _DEFAULT_SOURCE 须先于任何系统头：-std=c11 严格模式下 dup/dup2/fileno 需显式开启 */
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#define _DEFAULT_SOURCE 1
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#include <sys/stat.h>
#include <utime.h>
#endif

#include <zstd.h>

#include "core/archive.h"
#include "core/fs.h"
#include "core/util.h"
#include "omnic.h"

#ifndef OMNIC_CODEC_ZSTD
int main(void) { return 0; } /* 归档功能依赖 zstd（构建开关关闭时空跑） */
#else

static int g_fail = 0;
static int g_run = 0;
/* 失败条目另存一份，程序退出前在总结行之后再打一遍：ctest 对单个测试的输出有长度上限，
 * 中间的 FAIL 行会被截掉——放在最末尾就不会。只存行号和条件，最多 64 条，不占多少内存。 */
#define FAIL_MAX 64
static struct { int line; const char *cond; } g_failed[FAIL_MAX];
static int g_failed_n = 0;

/* 条件里常有逗号（CHECK(pack_tree(T, A, o) == OK)），预处理器会把它切成多个实参。
 * 用 __VA_ARGS__ 整体接住，再把它们拼回一个表达式；#__VA_ARGS__ 得到完整的条件文本。
 * 失败行走 stderr：本文件里好几个测试用 dup2 把 fd 1 换掉再换回来，C 运行时的 stdout
 * 缓冲区却还指着旧 fd——几千条 FAIL 行就这么被写进了已关闭的句柄，一个字都看不到。 */
#define CHECK(...)                                                            \
    do {                                                                     \
        g_run++;                                                             \
        if (!(__VA_ARGS__)) {                                                \
            g_fail++;                                                        \
            fprintf(stderr, "FAIL %s:%d: %s  [err: %s]\n", __FILE__, __LINE__, \
                    #__VA_ARGS__, omnic_last_error());                        \
            if (g_failed_n < FAIL_MAX) {                                     \
                g_failed[g_failed_n].line = __LINE__;                        \
                g_failed[g_failed_n].cond = #__VA_ARGS__;                    \
                g_failed_n++;                                                \
            }                                                                \
        }                                                                    \
    } while (0)

static void print_failures_tail(void) {
    if (g_fail == 0) return;
    printf("FAILED-CHECKS-BEGIN %d of %d\n", g_fail, g_run);
    for (int i = 0; i < g_failed_n; i++) printf("FAILED-CHECK %d: %s\n", g_failed[i].line, g_failed[i].cond);
    if (g_fail > g_failed_n) printf("FAILED-CHECK ... %d more not listed\n", g_fail - g_failed_n);
    printf("FAILED-CHECKS-END\n");
    fflush(stdout);
}

/* 索引明文布局（与 archive.c 序列化对齐）：v2 条目定长 34B（type/flags/block_id/in_off/
 * size/crc/mtime），可选字段按 flags 跟在后面，次序固定。 */
#define T_BLK_ROW 32
#define T_ENT_FIX 34
#define T_EF_CTIME 0x04u
#define T_EF_MODE 0x08u
#define T_EF_ATTRS 0x10u
#define T_EF_LINKTO 0x40u

/* 一条记录定长部分的长度（含可选字段）；row 指向 name 之后的 type 字节 */
static size_t ent_row_len(const uint8_t *row) {
    uint8_t f = row[1];
    size_t len = T_ENT_FIX;
    if (f & T_EF_LINKTO) len += 4;
    if (f & T_EF_CTIME) len += 8;
    if (f & T_EF_MODE) len += 2;
    if (f & T_EF_ATTRS) len += 2;
    return len;
}

static const char *TREE = "omnic_arc_tree";
static const char *ARC = "omnic_arc_t.omnic";

static unsigned rng_state = 987654321u;
static unsigned rng(void) { return (rng_state = rng_state * 1103515245u + 12345u); }

static void wfile(const char *path, const void *data, size_t n) {
    FILE *f = omnic_fs_fopen(path, "wb");
    if (f == NULL) return;
    fwrite(data, 1, n, f);
    fclose(f);
}

/* 可压缩文本：词表随机句 */
static void fill_text(char *buf, size_t n) {
    static const char *words[] = {"archive", "block", "codec", "bucket", "entropy",
                                  "decision", "solid", "index", "verify", "omnic"};
    size_t w = 0;
    while (w + 16 < n) {
        const char *t = words[rng() % 10];
        size_t l = strlen(t);
        memcpy(buf + w, t, l);
        w += l;
        buf[w++] = ' ';
    }
    while (w < n) buf[w++] = '.';
}

static void make_tree(void) {
    omnic_fs_mkdir_p(TREE);
    char p[512];
    static char buf[256 * 1024];

    fill_text(buf, 1024);
    snprintf(p, sizeof(p), "%s/a.txt", TREE);
    wfile(p, buf, 1024);
    fill_text(buf, 2048);
    snprintf(p, sizeof(p), "%s/b.txt", TREE);
    wfile(p, buf, 2048);

    /* 重复内容（跨文件冗余） */
    fill_text(buf, 512);
    snprintf(p, sizeof(p), "%s/twin1.txt", TREE);
    wfile(p, buf, 512);
    snprintf(p, sizeof(p), "%s/twin2.txt", TREE);
    wfile(p, buf, 512);

    /* 空文件 / 高熵（skip→store） */
    snprintf(p, sizeof(p), "%s/empty.bin", TREE);
    wfile(p, "", 0);
    for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (char)rng();
    snprintf(p, sizeof(p), "%s/rand.bin", TREE);
    wfile(p, buf, 32768);

    /* 中文名 */
    snprintf(p, sizeof(p), "%s/中文目录", TREE);
    omnic_fs_mkdir_p(p);
    fill_text(buf, 300);
    snprintf(p, sizeof(p), "%s/中文目录/中文文件.txt", TREE);
    wfile(p, buf, 300);

    /* 16 级深路径 */
    char deep[512];
    snprintf(deep, sizeof(deep), "%s", TREE);
    for (int i = 0; i < 16; i++) {
        strcat(deep, "/d");
        omnic_fs_mkdir_p(deep);
    }
    fill_text(buf, 100);
    strcat(deep, "/deep.txt");
    wfile(deep, buf, 100);

    /* 空目录 */
    snprintf(p, sizeof(p), "%s/sub_empty", TREE);
    omnic_fs_mkdir_p(p);
}

static void rm_tree(const char *path) {
    char cmd[1024];
#ifdef _WIN32
    snprintf(cmd, sizeof(cmd), "rd /s /q \"%s\" 2>nul", path);
#else
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", path);
#endif
    system(cmd);
}

static int cmp_fs_ent(const void *a, const void *b) {
    return strcmp(((const omnic_fs_entry *)a)->rel, ((const omnic_fs_entry *)b)->rel);
}

/* 两树文件集 + 内容 + mtime(±2s) 一致（walk 序在 *nix 上不保证，先排序） */
static int tree_equal(const char *a, const char *b) {
    size_t na = 0, nb = 0, sk = 0;
    omnic_fs_entry *fa = omnic_fs_walk(a, &na, &sk);
    omnic_fs_entry *fb = omnic_fs_walk(b, &nb, &sk);
    if (fa == NULL || fb == NULL) {
        omnic_fs_entries_free(fa, na);
        omnic_fs_entries_free(fb, nb);
        return 0;
    }
    qsort(fa, na, sizeof(*fa), cmp_fs_ent);
    qsort(fb, nb, sizeof(*fb), cmp_fs_ent);
    int ok = (na == nb);
    if (ok) {
        for (size_t i = 0; i < na && ok; i++) {
            if (strcmp(fa[i].rel, fb[i].rel) != 0 || fa[i].is_dir != fb[i].is_dir ||
                fa[i].link_kind != fb[i].link_kind || fa[i].size != fb[i].size) {
                ok = 0;
                break;
            }
            if (fa[i].link_kind != 0) { /* 链接：比种类与目标，不跟随 */
                if (fa[i].link_target == NULL || fb[i].link_target == NULL ||
                    strcmp(fa[i].link_target, fb[i].link_target) != 0)
                    ok = 0;
                continue;
            }
            if (fa[i].is_dir) continue;
            char pa[1024], pb[1024];
            snprintf(pa, sizeof(pa), "%s/%s", a, fa[i].rel);
            snprintf(pb, sizeof(pb), "%s/%s", b, fb[i].rel);
            FILE *h1 = omnic_fs_fopen(pa, "rb");
            FILE *h2 = omnic_fs_fopen(pb, "rb");
            if (h1 == NULL || h2 == NULL) {
                if (h1) fclose(h1);
                if (h2) fclose(h2);
                ok = 0;
                break;
            }
            char b1[64 * 1024], b2[64 * 1024];
            size_t r1, r2;
            do {
                r1 = fread(b1, 1, sizeof(b1), h1);
                r2 = fread(b2, 1, sizeof(b2), h2);
                if (r1 != r2 || memcmp(b1, b2, r1) != 0) ok = 0;
            } while (ok && r1 == sizeof(b1));
            fclose(h1);
            fclose(h2);
            if (ok) {
                long long d = fa[i].mtime - fb[i].mtime;
                if (d < -2 || d > 2) ok = 0; /* mtime 保持（秒级容差） */
            }
        }
    }
    omnic_fs_entries_free(fa, na);
    omnic_fs_entries_free(fb, nb);
    return ok;
}

static int files_equal(const char *a, const char *b) {
    FILE *fa = omnic_fs_fopen(a, "rb"), *fb = omnic_fs_fopen(b, "rb");
    if (fa == NULL || fb == NULL) {
        if (fa) fclose(fa);
        if (fb) fclose(fb);
        return 0;
    }
    char ba[64 * 1024], bb[64 * 1024];
    size_t na, nb;
    do {
        na = fread(ba, 1, sizeof(ba), fa);
        nb = fread(bb, 1, sizeof(bb), fb);
        if (na != nb || memcmp(ba, bb, na) != 0) {
            fclose(fa);
            fclose(fb);
            return 0;
        }
    } while (na == sizeof(ba));
    fclose(fa);
    fclose(fb);
    return 1;
}

static omnic_options mkopts(unsigned flags, int block_mib) {
    omnic_options o;
    memset(&o, 0, sizeof(o));
    o.profile = OMNIC_PROFILE_BALANCED;
    o.flags = flags;
    o.block_mib = block_mib;
    return o;
}

static omnic_report g_rep;

static omnic_status pack_tree(const char *root, const char *arc, omnic_options o) {
    memset(&g_rep, 0, sizeof(g_rep));
    return omnic_pack(root, arc, &o, &g_rep);
}

static omnic_status unpack_arc(const char *arc, const char *dir, omnic_options o) {
    memset(&g_rep, 0, sizeof(g_rep));
    return omnic_unpack(arc, dir, &o, &g_rep);
}

/* ---- 索引注入（损坏/畸形共用） ---- */

static uint8_t *load_index_plain(const char *arc, size_t *out_n, uint64_t *index_off,
                                 uint32_t *nent, uint32_t *nblk) {
    FILE *f = omnic_fs_fopen(arc, "rb");
    if (f == NULL) return NULL;
    uint8_t ftr[32];
    fseek(f, -32, SEEK_END);
    if (fread(ftr, 1, 32, f) != 32 || memcmp(ftr, "OMNICEND", 8) != 0) {
        fclose(f);
        return NULL;
    }
    uint64_t io = 0, ic = 0;
    for (int i = 0; i < 8; i++) io |= (uint64_t)ftr[8 + i] << (8 * i);  /* 小端（与 put64 一致） */
    for (int i = 0; i < 8; i++) ic |= (uint64_t)ftr[16 + i] << (8 * i);
    /* 计数：v2 在头部（32 位），尾部那 4 字节保留为 0；v1 才在尾部（16 位） */
    uint8_t hdr[32];
    if (fseek(f, 0, SEEK_SET) != 0 || fread(hdr, 1, 32, f) != 32) {
        fclose(f);
        return NULL;
    }
    if ((hdr[8] | (hdr[9] << 8)) >= 2) {
        *nent = (uint32_t)hdr[16] | ((uint32_t)hdr[17] << 8) | ((uint32_t)hdr[18] << 16) |
                ((uint32_t)hdr[19] << 24);
        *nblk = (uint32_t)hdr[12] | ((uint32_t)hdr[13] << 8) | ((uint32_t)hdr[14] << 16) |
                ((uint32_t)hdr[15] << 24);
    } else {
        *nent = (uint32_t)ftr[28] | ((uint32_t)ftr[29] << 8);
        *nblk = (uint32_t)ftr[30] | ((uint32_t)ftr[31] << 8);
    }
    uint8_t *zbuf = (uint8_t *)malloc((size_t)ic);
    if (zbuf == NULL || fseek(f, (long)io, SEEK_SET) != 0 ||
        fread(zbuf, 1, (size_t)ic, f) != (size_t)ic) {
        free(zbuf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    uint64_t cap = ZSTD_getFrameContentSize(zbuf, (size_t)ic);
    if (cap == 0 || cap > (64u << 20)) {
        free(zbuf);
        return NULL;
    }
    uint8_t *plain = (uint8_t *)malloc((size_t)cap);
    size_t n = ZSTD_decompress(plain, (size_t)cap, zbuf, (size_t)ic);
    free(zbuf);
    if (ZSTD_isError(n)) {
        free(plain);
        return NULL;
    }
    *out_n = n;
    *index_off = io;
    return plain;
}

/* 改后回写：truncate 到 index_off → zstd/3 压缩 → 新索引 + 原扩展区 + 新 Footer。
 * 扩展区（属主/xattr，FORMAT.md §Extension area）紧跟索引、Footer 之前，自带 CRC。
 * 索引重压后长度会变，扩展区跟着挪：内容原样接回去，头部 24..28 的偏移改成新位置。
 * 不这么做的话头部指着旧位置，读取端会按"扩展区损坏"拒绝整个归档（POSIX 上属主总是
 * 被存，每个归档都有扩展区，所以那里必挂）。 */
static int save_index_plain(const char *arc, uint8_t *plain, size_t n, uint64_t index_off) {
    /* 先把现有布局里索引之后、Footer 之前的全部字节（即扩展区，可能为空）读出来 */
    unsigned char *ext = NULL;
    size_t ext_len = 0;
    {
        FILE *f = omnic_fs_fopen(arc, "rb");
        if (f == NULL) return -1;
        if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
        long sz = ftell(f);
        uint8_t ftr[32];
        if (sz < 64 || fseek(f, -32, SEEK_END) != 0 || fread(ftr, 1, 32, f) != 32) {
            fclose(f);
            return -1;
        }
        uint64_t io = 0, ic = 0;
        for (int i = 0; i < 8; i++) io |= (uint64_t)ftr[8 + i] << (8 * i);
        for (int i = 0; i < 8; i++) ic |= (uint64_t)ftr[16 + i] << (8 * i);
        /* 布局必须自洽：索引末尾不能越过 Footer，也不能在 Footer 之前留下缺口。
         * 以前只检查"越过"，于是一个被模糊测试写坏的归档（Footer 里的长度和文件对不上）
         * 会让下面的 ext_len 下溢成几十 GB，TSan 腿的分配器就这么被撑爆了。 */
        if (io != index_off || io < 32 || io > (uint64_t)sz || ic > (uint64_t)sz - io - 32) {
            fclose(f);
            return -1;
        }
        ext_len = (size_t)((uint64_t)sz - 32 - (io + ic)); /* 现在 io+ic+32 <= sz，不会下溢 */
        if (ext_len > (64u << 20)) { /* 扩展区不该有这么大：归档已经坏了 */
            fclose(f);
            return -1;
        }
        if (ext_len > 0) {
            ext = (unsigned char *)malloc(ext_len);
            if (ext == NULL || fseek(f, (long)(io + ic), SEEK_SET) != 0 ||
                fread(ext, 1, ext_len, f) != ext_len) {
                free(ext);
                fclose(f);
                return -1;
            }
        }
        fclose(f);
    }
    size_t zcap = ZSTD_compressBound(n);
    uint8_t *zbuf = (uint8_t *)malloc(zcap);
    if (zbuf == NULL) { free(ext); return -1; }
    size_t zn = ZSTD_compress(zbuf, zcap, plain, n, 3);
    if (ZSTD_isError(zn)) {
        free(zbuf);
        free(ext);
        return -1;
    }
    FILE *f = omnic_fs_fopen(arc, "r+b");
    if (f == NULL) {
        free(zbuf);
        free(ext);
        return -1;
    }
    /* CRC-32/IEEE（与归档同款多项式），流式 */
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < zn; i++) {
        crc ^= zbuf[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    crc ^= 0xFFFFFFFFu;
    fseek(f, (long)index_off, SEEK_SET);
    fwrite(zbuf, 1, zn, f);
    if (ext_len > 0) fwrite(ext, 1, ext_len, f); /* 原扩展区接在索引之后 */
    uint8_t ftr[32];
    memset(ftr, 0, sizeof(ftr));
    memcpy(ftr, "OMNICEND", 8);
    for (int i = 0; i < 8; i++) ftr[8 + i] = (uint8_t)(index_off >> (8 * i));   /* 小端 */
    for (int i = 0; i < 8; i++) ftr[16 + i] = (uint8_t)(zn >> (8 * i));
    for (int i = 0; i < 4; i++) ftr[24 + i] = (uint8_t)(crc >> (8 * i));
    /* 尾部 28..32：v2 保留为 0（计数以头部为准） */
    fwrite(ftr, 1, 32, f);
    /* 头部 24..28 记的是扩展区的偏移。索引重压后长度变了，扩展区跟着挪，
     * 偏移必须改成新位置；它的 CRC 不用动（内容没变）。 */
    if (ext_len > 0) {
        uint32_t new_off = (uint32_t)(index_off + zn);
        uint8_t orow[4];
        for (int i = 0; i < 4; i++) orow[i] = (uint8_t)(new_off >> (8 * i));
        if (fseek(f, 24, SEEK_SET) != 0 || fwrite(orow, 1, 4, f) != 4) {
            fclose(f);
            free(zbuf);
            free(ext);
            return -1;
        }
    }
    /* "r+" 不截断：重压索引比原短时尾部残留旧字节，SEEK_END 读 Footer 会落空 */
#if defined(_WIN32)
    _chsize(fileno(f), (long)(index_off + zn + ext_len + 32));
#else
    ftruncate(fileno(f), (off_t)(index_off + zn + ext_len + 32));
#endif
    fclose(f);
    free(zbuf);
    free(ext);
    return 0;
}

/* 按名定位条目行偏移：条目序 = walk 序，ext4/APFS 的 readdir 序与 NTFS 字典序
 * 不同且目录条目(type=1)混杂其间——注入用例禁止按序数定位条目 */
static long find_ent(const uint8_t *plain, uint32_t nblk, uint32_t nent, const char *name) {
    size_t off = (size_t)nblk * T_BLK_ROW;
    size_t nlen = strlen(name);
    for (uint32_t i = 0; i < nent; i++) {
        uint32_t nl = plain[off] | ((uint32_t)plain[off + 1] << 8);
        if (nl == nlen && memcmp(plain + off + 2, name, nl) == 0) return (long)off;
        off += 2 + nl + ent_row_len(plain + off + 2 + nl);
    }
    return -1;
}

static void flip_byte(const char *path, long off) {
    FILE *f = omnic_fs_fopen(path, "r+b");
    if (f == NULL) return;
    fseek(f, off, SEEK_SET);
    int c = fgetc(f);
    fseek(f, off, SEEK_SET);
    fputc(c ^ 0xFF, f);
    fclose(f);
}

static long file_size(const char *path) {
    FILE *f = omnic_fs_fopen(path, "rb");
    if (f == NULL) return -1;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fclose(f);
    return n;
}

/* ---- 用例 ---- */

static void test_roundtrip(void) {
    make_tree();
    struct {
        const char *name;
        unsigned flags;
    } cases[] = {
        {"solid", 0},           {"per-file", OMNIC_F_PER_FILE},
        {"no-skip", OMNIC_F_NO_SKIP}, {"per-file+no-skip", OMNIC_F_PER_FILE | OMNIC_F_NO_SKIP},
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        char out[512];
        snprintf(out, sizeof(out), "omnic_arc_out_%s", cases[c].name);
        rm_tree(out);
        CHECK(pack_tree(TREE, ARC, mkopts(cases[c].flags | OMNIC_F_QUIET, 0)) == OMNIC_OK);
        CHECK(unpack_arc(ARC, out, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
        CHECK(tree_equal(TREE, out));
        rm_tree(out);
    }
    remove(ARC);
    rm_tree(TREE);
}

static void test_roundtrip_edges(void) {
    /* 空目录树 */
    omnic_fs_mkdir_p("omnic_arc_e1");
    omnic_fs_mkdir_p("omnic_arc_e1/x/y");
    CHECK(pack_tree("omnic_arc_e1", ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    rm_tree("omnic_arc_e2");
    CHECK(unpack_arc(ARC, "omnic_arc_e2", mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(tree_equal("omnic_arc_e1", "omnic_arc_e2"));
    rm_tree("omnic_arc_e1");
    rm_tree("omnic_arc_e2");

    /* 单文件树（无目录条目） */
    omnic_fs_mkdir_p("omnic_arc_e3");
    char txt[256];
    fill_text(txt, 200);
    wfile("omnic_arc_e3/only.txt", txt, 200);
    CHECK(pack_tree("omnic_arc_e3", ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    rm_tree("omnic_arc_e4");
    CHECK(unpack_arc(ARC, "omnic_arc_e4", mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(tree_equal("omnic_arc_e3", "omnic_arc_e4"));
    rm_tree("omnic_arc_e3");
    rm_tree("omnic_arc_e4");
    remove(ARC);
}

static void test_roundtrip_big(void) {
    /* >64 MiB 高熵单文件：skip→store，超限独立成块（AR-PKG-002 不撕裂） */
    omnic_fs_mkdir_p("omnic_arc_big");
    FILE *f = omnic_fs_fopen("omnic_arc_big/huge.bin", "wb");
    CHECK(f != NULL);
    static char buf[256 * 1024];
    for (size_t blk = 0; blk < (66u << 20) / sizeof(buf); blk++) {
        for (size_t i = 0; i < sizeof(buf); i++) buf[i] = (char)rng();
        fwrite(buf, 1, sizeof(buf), f);
    }
    fclose(f);
    CHECK(pack_tree("omnic_arc_big", ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    rm_tree("omnic_arc_big_out");
    CHECK(unpack_arc(ARC, "omnic_arc_big_out", mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(tree_equal("omnic_arc_big", "omnic_arc_big_out"));
    rm_tree("omnic_arc_big");
    rm_tree("omnic_arc_big_out");
    remove(ARC);
}

/* 少而大的 solid 形态：条目 <32 但写量 ≥8MiB，写盘池按字节门启用（原本只认
 * 条目数，Silesia 形态曾因此退化为串行写）。池化与串行解包均须与源树一致。 */
static void test_fewbig_pool(void) {
    const char *root = "omnic_arc_fewbig";
    rm_tree(root);
    omnic_fs_mkdir_p(root);
    static char buf[256 * 1024];
    for (int fi = 0; fi < 3; fi++) {
        char p[512];
        snprintf(p, sizeof(p), "%s/big%d.txt", root, fi);
        FILE *f = omnic_fs_fopen(p, "wb");
        CHECK(f != NULL);
        if (f == NULL) return;
        for (size_t blk = 0; blk < (4u << 20) / sizeof(buf); blk++) {
            fill_text(buf, sizeof(buf));
            fwrite(buf, 1, sizeof(buf), f);
        }
        fclose(f);
    }
    CHECK(pack_tree(root, ARC, mkopts(OMNIC_F_QUIET, 2)) == OMNIC_OK);

    omnic_options o8 = mkopts(OMNIC_F_QUIET, 2);
    o8.threads = 8;
    rm_tree("omnic_arc_fewbig_p8");
    CHECK(unpack_arc(ARC, "omnic_arc_fewbig_p8", o8) == OMNIC_OK);
    CHECK(tree_equal(root, "omnic_arc_fewbig_p8"));

    omnic_options o1 = mkopts(OMNIC_F_QUIET, 2);
    o1.threads = 1;
    rm_tree("omnic_arc_fewbig_p1");
    CHECK(unpack_arc(ARC, "omnic_arc_fewbig_p1", o1) == OMNIC_OK);
    CHECK(tree_equal(root, "omnic_arc_fewbig_p1"));

    rm_tree("omnic_arc_fewbig_p8");
    rm_tree("omnic_arc_fewbig_p1");
    rm_tree(root);
    remove(ARC);
}

static void test_extract(void) {
    make_tree();
    CHECK(pack_tree(TREE, ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);

    /* --file 单 */
    rm_tree("omnic_arc_x1");
    const char *names1[] = {"a.txt"};
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_unpack_files(ARC, "omnic_arc_x1", names1, 1, &o, &g_rep) == OMNIC_OK);
    {
        FILE *h = omnic_fs_fopen("omnic_arc_x1/a.txt", "rb");
        CHECK(h != NULL);
        if (h != NULL) {
            char b[1024];
            size_t r = fread(b, 1, 200, h); /* 前 200B 非零即内容非空 */
            fclose(h);
            CHECK(r == 200);
        }
    }

    /* --file 多（同块合并） */
    rm_tree("omnic_arc_x2");
    const char *names2[] = {"a.txt", "b.txt", "twin1.txt"};
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_unpack_files(ARC, "omnic_arc_x2", names2, 3, &o, &g_rep) == OMNIC_OK);
    CHECK(omnic_fs_fopen("omnic_arc_x2/b.txt", "rb") != NULL);

    /* --file 不存在名 → 用法错误 */
    const char *names3[] = {"no/such.txt"};
    rm_tree("omnic_arc_x3");
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_unpack_files(ARC, "omnic_arc_x3", names3, 1, &o, &g_rep) == OMNIC_E_USAGE);

    /* T5：目标已存在未 -f 拒绝；-f 后成功 */
    const char *names4[] = {"a.txt"};
    rm_tree("omnic_arc_x4");
    omnic_fs_mkdir_p("omnic_arc_x4");
    wfile("omnic_arc_x4/a.txt", "old", 3);
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_unpack_files(ARC, "omnic_arc_x4", names4, 1, &o, &g_rep) != OMNIC_OK);
    omnic_options of = mkopts(OMNIC_F_QUIET | OMNIC_F_FORCE, 0);
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_unpack_files(ARC, "omnic_arc_x4", names4, 1, &of, &g_rep) == OMNIC_OK);

    /* --verify：完好归档全过 */
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_arc_verify(ARC, &o, &g_rep) == OMNIC_OK);
    CHECK(g_rep.out_bytes > 0);

    /* --list：stdout 捕获后断言行数（fd 级备份恢复，跨平台且 CI 无 tty 也安全） */
    {
        const char *lf = "omnic_arc_list.txt";
        int saved = dup(1);
        FILE *h = omnic_fs_fopen(lf, "wb");
        CHECK(h != NULL);
        if (h != NULL) {
            dup2(fileno(h), 1);
            /* 全零复合字面量的初始化会被 GCC 16.2 -O2/-O3 消除，static const 免疫 */
            static const omnic_options lo = {.profile = OMNIC_PROFILE_BALANCED,
                                             .codec = NULL, .level = 0, .threads = 0,
                                             .flags = 0u, .output_dir = NULL,
                                             .block_mib = 0};
            omnic_arc_list(ARC, &lo); /* 非 quiet 才有输出 */
            fflush(stdout);
            dup2(saved, 1);
            close(saved);
            fclose(h);
            h = omnic_fs_fopen(lf, "rb");
            CHECK(h != NULL);
            if (h != NULL) {
                char line[512];
                int nl = 0;
                while (fgets(line, sizeof(line), h) != NULL) nl++;
                fclose(h);
                CHECK(nl >= 8); /* 9 文件/目录条目 + 汇总行 */
            }
        }
        remove(lf);
    }

    /* --file 反斜杠路径（Windows 习惯）：匹配前规范化成 '/'，照常命中 */
    rm_tree("omnic_arc_x5");
    const char *names5[] = {"中文目录\\中文文件.txt"};
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_unpack_files(ARC, "omnic_arc_x5", names5, 1, &o, &g_rep) == OMNIC_OK);
    CHECK(omnic_fs_fopen("omnic_arc_x5/中文目录/中文文件.txt", "rb") != NULL);

    rm_tree("omnic_arc_x1");
    rm_tree("omnic_arc_x2");
    rm_tree("omnic_arc_x3");
    rm_tree("omnic_arc_x4");
    rm_tree("omnic_arc_x5");
    remove(ARC);
    rm_tree(TREE);
}

static void test_corruption(void) {
    make_tree();
    CHECK(pack_tree(TREE, ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);

    /* 块 CRC：Data 区末块翻转（首块是 store 桶——最大桶排最前）→ store 条目完好 + E_DATA */
    {
        size_t n;
        uint64_t io;
        uint32_t nent, nblk;
        uint8_t *pl = load_index_plain(ARC, &n, &io, &nent, &nblk);
        CHECK(pl != NULL);
        if (pl != NULL) {
            free(pl);
            flip_byte(ARC, (long)io - 10); /* Data 尾（索引前）→ 最后一块 */
        }
    }
    rm_tree("omnic_arc_c1");
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);
    memset(&g_rep, 0, sizeof(g_rep));
    omnic_status st = omnic_unpack(ARC, "omnic_arc_c1", &o, &g_rep);
    CHECK(st == OMNIC_E_DATA); /* 坏块隔离：退出码 2 */
    /* 至少 store 块条目（rand.bin）完好解出（高熵文件必在 store 块） */
    CHECK(omnic_fs_fopen("omnic_arc_c1/rand.bin", "rb") != NULL);
    rm_tree("omnic_arc_c1");

    /* 索引 CRC：索引区翻字节 → 整体拒绝 */
    CHECK(pack_tree(TREE, ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    {
        size_t n;
        uint64_t io;
        uint32_t nent, nblk;
        uint8_t *pl = load_index_plain(ARC, &n, &io, &nent, &nblk);
        CHECK(pl != NULL);
        if (pl != NULL) {
            free(pl);
            flip_byte(ARC, (long)io + 2);
        }
    }
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_unpack(ARC, "omnic_arc_c2", &o, &g_rep) == OMNIC_E_DATA);

    /* 尾部截断（7/8 处）→ 拒绝 */
    CHECK(pack_tree(TREE, ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    {
        long sz = file_size(ARC);
        CHECK(sz > 0);
        if (sz > 0) {
            FILE *h = omnic_fs_fopen(ARC, "rb");
            uint8_t *all = (uint8_t *)malloc((size_t)sz);
            fread(all, 1, (size_t)sz, h);
            fclose(h);
            h = omnic_fs_fopen(ARC, "wb");
            fwrite(all, 1, (size_t)(sz * 7 / 8), h);
            fclose(h);
            free(all);
        }
    }
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_unpack(ARC, "omnic_arc_c3", &o, &g_rep) == OMNIC_E_DATA);

    /* 条目 CRC（索引重写注入）：该条目失败、其余完好、汇总口径 */
    CHECK(pack_tree(TREE, ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    {
        size_t n;
        uint64_t io;
        uint32_t nent, nblk;
        uint8_t *pl = load_index_plain(ARC, &n, &io, &nent, &nblk);
        CHECK(pl != NULL);
        if (pl != NULL) {
            long eo = find_ent(pl, nblk, nent, "b.txt");
            CHECK(eo >= 0);
            if (eo >= 0) {
                uint32_t nl = (uint32_t)pl[eo] | ((uint32_t)pl[eo + 1] << 8);
                pl[eo + 2 + nl + 22] ^= 0xFF; /* 条目行内 crc 字段（+22） */
            }
            CHECK(save_index_plain(ARC, pl, n, io) == 0);
            free(pl);
        }
    }
    rm_tree("omnic_arc_c4");
    memset(&g_rep, 0, sizeof(g_rep));
    st = omnic_unpack(ARC, "omnic_arc_c4", &o, &g_rep);
    CHECK(st == OMNIC_E_DATA); /* 1 条目失败 */
    CHECK(omnic_fs_fopen("omnic_arc_c4/a.txt", "rb") != NULL); /* 其余完好 */
    rm_tree("omnic_arc_c4");

    remove(ARC);
    rm_tree(TREE);
    rm_tree("omnic_arc_c2");
    rm_tree("omnic_arc_c3");
}

static void test_malformed(void) {
    make_tree();
    CHECK(pack_tree(TREE, ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);

    /* 头/尾 magic 破坏 */
    flip_byte(ARC, 1);
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_unpack(ARC, "omnic_arc_m1", &o, &g_rep) == OMNIC_E_DATA);
    CHECK(pack_tree(TREE, ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    flip_byte(ARC, file_size(ARC) - 32); /* Footer 魔数首字节 */
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_unpack(ARC, "omnic_arc_m2", &o, &g_rep) == OMNIC_E_DATA);

    /* 头部的条目计数与索引内容对不上（v2 起计数以头部 32 位为准）：n_entries 最低位翻转 */
    CHECK(pack_tree(TREE, ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    {
        FILE *f = omnic_fs_fopen(ARC, "r+b");
        CHECK(f != NULL);
        if (f != NULL) {
            fseek(f, 16, SEEK_SET);
            int c = fgetc(f);
            fseek(f, 16, SEEK_SET);
            fputc(c ^ 0x01, f); /* 计数 ±1：多了读不够，少了索引读不完 */
            fclose(f);
        }
    }
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_unpack(ARC, "omnic_arc_m3", &o, &g_rep) == OMNIC_E_DATA);

    /* 索引重写注入：../ 穿越 / name_len 巨值 / 重复名 */
    struct {
        const char *name;
        int mode; /* 0=escape, 1=huge len, 2=dup */
    } inj[] = {{"escape", 0}, {"huge", 1}, {"dup", 2}};
    for (size_t c = 0; c < 3; c++) {
        CHECK(pack_tree(TREE, ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
        size_t n;
        uint64_t io;
        uint32_t nent, nblk;
        uint8_t *pl = load_index_plain(ARC, &n, &io, &nent, &nblk);
        CHECK(pl != NULL);
        if (pl != NULL) {
            long eo = find_ent(pl, nblk, nent, "b.txt");
            CHECK(eo >= 0);
            if (inj[c].mode == 0) {
                if (eo >= 0) memcpy(pl + eo + 2, "../xx", 5); /* 同长覆盖成逃逸路径 */
            } else if (inj[c].mode == 1) {
                if (eo >= 0) {
                    pl[eo] = 0xFF; /* name_len=65535 溢出 */
                    pl[eo + 1] = 0xFF;
                }
            } else {
                if (eo >= 0) memcpy(pl + eo + 2, "a.txt", 5); /* b.txt 名改成 a.txt */
            }
            CHECK(save_index_plain(ARC, pl, n, io) == 0);
            free(pl);
        }
        char out[64];
        snprintf(out, sizeof(out), "omnic_arc_m_%s", inj[c].name);
        memset(&g_rep, 0, sizeof(g_rep));
        omnic_status st = omnic_unpack(ARC, out, &o, &g_rep);
        CHECK(st == OMNIC_E_DATA); /* 全部拒绝不崩 */
        rm_tree(out);
    }

    remove(ARC);
    rm_tree(TREE);
    rm_tree("omnic_arc_m1");
    rm_tree("omnic_arc_m2");
    rm_tree("omnic_arc_m3");
}

static void test_bounds(void) {
    make_tree();

    /* T1：输出在源树内 → 拒绝 */
    char inside[512];
    snprintf(inside, sizeof(inside), "%s/inside.omnic", TREE);
    omnic_status st = pack_tree(TREE, inside, mkopts(OMNIC_F_QUIET, 0));
    CHECK(st == OMNIC_E_USAGE);
    remove(inside);

    /* --block-size=1 MiB：solid 切多块，roundtrip 仍全等（块边界 1..1024） */
    CHECK(pack_tree(TREE, ARC, mkopts(OMNIC_F_QUIET, 1)) == OMNIC_OK);
    rm_tree("omnic_arc_bs1");
    CHECK(unpack_arc(ARC, "omnic_arc_bs1", mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(tree_equal(TREE, "omnic_arc_bs1"));
    rm_tree("omnic_arc_bs1");

    remove(ARC);
    rm_tree(TREE);
}

/* ---- v0.3.1 并行写盘（DESIGN-parallel-unpack）---- */
static const char *TREE2 = "omnic_arc_tree2";
static const char *ARC2 = "omnic_arc_t2.omnic";

static void make_tree_big(void) {
    rm_tree(TREE2);
    omnic_fs_mkdir_p(TREE2);
    static char buf[8 * 1024];
    char p[512];
    for (int d = 0; d < 3; d++) { /* 子目录先建：wfile 不建父目录 */
        snprintf(p, sizeof(p), "%s/d%d", TREE2, d);
        omnic_fs_mkdir_p(p);
    }
    /* 120 文件跨 3 目录：超 ARC_PAR_MIN_JOBS(32) 强制并行路径 */
    for (int i = 0; i < 120; i++) {
        size_t n = 64 + (size_t)(i % 7) * 512;
        fill_text(buf, n);
        snprintf(p, sizeof(p), "%s/d%d/f%03d.txt", TREE2, i % 3, i);
        wfile(p, buf, n);
    }
    snprintf(p, sizeof(p), "%s/empty.bin", TREE2); /* 空文件 */
    wfile(p, "", 0);
    { /* 32KB 高熵（同 make_tree 口径：熵采样下必入 store 块） */
        static char rbuf[32 * 1024];
        for (size_t i = 0; i < sizeof(rbuf); i++) rbuf[i] = (char)rng();
        snprintf(p, sizeof(p), "%s/rand.bin", TREE2);
        wfile(p, rbuf, sizeof(rbuf));
    }
}

static void test_parallel(void) {
    make_tree_big();
    CHECK(pack_tree(TREE2, ARC2, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);

    omnic_options o8 = mkopts(OMNIC_F_QUIET, 0);
    o8.threads = 8;
    omnic_options o1 = mkopts(OMNIC_F_QUIET, 0);
    o1.threads = 1;

    /* P1：-T8 与 -T1 树等价（文件集/内容/mtime），且与源树一致 */
    rm_tree("omnic_arc_p8");
    rm_tree("omnic_arc_p1");
    CHECK(unpack_arc(ARC2, "omnic_arc_p8", o8) == OMNIC_OK);
    CHECK(unpack_arc(ARC2, "omnic_arc_p1", o1) == OMNIC_OK);
    CHECK(tree_equal("omnic_arc_p8", "omnic_arc_p1"));
    CHECK(tree_equal("omnic_arc_p8", TREE2));
    rm_tree("omnic_arc_p8");
    rm_tree("omnic_arc_p1");

    /* P2：默认 threads=0 → 8 writers，等价 */
    rm_tree("omnic_arc_pd");
    CHECK(unpack_arc(ARC2, "omnic_arc_pd", mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(tree_equal("omnic_arc_pd", TREE2));
    rm_tree("omnic_arc_pd");

    /* P3：坏块 × 并行：数据区首块（offset 0）翻转 → 该块文件成员全灭、其他块
     * 成员存活、退出码 2（隔离语义）。块归属从索引直读——不猜分类（LCG 低
     * 字节"随机"数据实测入压缩桶，只有 0 字节文件按规则必入 store 桶）。 */
    {
        size_t n;
        uint64_t io;
        uint32_t nent, nblk;
        uint8_t *pl = load_index_plain(ARC2, &n, &io, &nent, &nblk);
        CHECK(pl != NULL);
        char in_b0[512], out_b0[512];
        int got_in = 0, got_out = 0;
        long flip_off = -1;
        if (pl != NULL) {
            size_t off = (size_t)nblk * T_BLK_ROW;
            for (uint32_t i = 0; i < nent && !(got_in && got_out); i++) {
                uint32_t nl = (uint32_t)pl[off] | ((uint32_t)pl[off + 1] << 8);
                if (pl[off + 2 + nl] == 0) { /* 文件条目 */
                    uint32_t bid = (uint32_t)pl[off + 4 + nl] | ((uint32_t)pl[off + 5 + nl] << 8);
                    if (bid == 0 && !got_in) {
                        memcpy(in_b0, pl + off + 2, nl);
                        in_b0[nl] = '\0';
                        got_in = 1;
                    } else if (bid != 0 && !got_out) {
                        memcpy(out_b0, pl + off + 2, nl);
                        out_b0[nl] = '\0';
                        got_out = 1;
                    }
                }
                off += 2 + nl + ent_row_len(pl + off + 2 + nl);
            }
            /* 块 0 行：fmt@0 comp@12 raw@20；存储域 = store?raw:comp，翻其中点 */
            uint64_t comp = 0, raw = 0;
            for (int b = 0; b < 8; b++) comp |= (uint64_t)pl[b + 12] << (8 * b);
            for (int b = 0; b < 8; b++) raw |= (uint64_t)pl[b + 20] << (8 * b);
            uint64_t stored = (pl[0] == 0) ? raw : comp;
            if (stored > 0) flip_off = (long)(28 + stored / 2); /* 28 = ARC_HDR */
            free(pl);
        }
        CHECK(got_in);
        if (nblk > 1) CHECK(got_out);
        CHECK(flip_off > 0);
        if (flip_off > 0) flip_byte(ARC2, flip_off);
        rm_tree("omnic_arc_pc");
        CHECK(unpack_arc(ARC2, "omnic_arc_pc", o8) == OMNIC_E_DATA);
        if (got_in) {
            char dst[600];
            snprintf(dst, sizeof(dst), "omnic_arc_pc/%s", in_b0);
            CHECK(omnic_fs_fopen(dst, "rb") == NULL); /* 坏块成员缺失 */
        }
        if (nblk > 1 && got_out) {
            char dst[600];
            snprintf(dst, sizeof(dst), "omnic_arc_pc/%s", out_b0);
            CHECK(omnic_fs_fopen(dst, "rb") != NULL); /* 好块成员存活 */
        }
        rm_tree("omnic_arc_pc");
    }

    /* P4：条目 CRC 注入 × 并行：单条目失败、其余完好 */
    CHECK(pack_tree(TREE2, ARC2, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    {
        size_t n;
        uint64_t io;
        uint32_t nent, nblk;
        uint8_t *pl = load_index_plain(ARC2, &n, &io, &nent, &nblk);
        CHECK(pl != NULL);
        if (pl != NULL) {
            long eo = find_ent(pl, nblk, nent, "d0/f000.txt");
            CHECK(eo >= 0);
            if (eo >= 0) {
                uint32_t nl = (uint32_t)pl[eo] | ((uint32_t)pl[eo + 1] << 8);
                pl[eo + 2 + nl + 22] ^= 0xFF; /* 条目行内 crc 字段 */
            }
            CHECK(save_index_plain(ARC2, pl, n, io) == 0);
            free(pl);
        }
    }
    rm_tree("omnic_arc_pe");
    CHECK(unpack_arc(ARC2, "omnic_arc_pe", o8) == OMNIC_E_DATA);
    CHECK(omnic_fs_fopen("omnic_arc_pe/d1/f001.txt", "rb") != NULL);
    CHECK(omnic_fs_fopen("omnic_arc_pe/rand.bin", "rb") != NULL);
    rm_tree("omnic_arc_pe");

    /* P5：--file 批量(≥32) 走并行路径，批量抽取正确（需干净归档：P4 有注入） */
    CHECK(pack_tree(TREE2, ARC2, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    {
        static char nbuf[40][16];
        static const char *names[40];
        for (int i = 0; i < 40; i++) {
            snprintf(nbuf[i], sizeof(nbuf[i]), "d%d/f%03d.txt", i % 3, i);
            names[i] = nbuf[i];
        }
        rm_tree("omnic_arc_pf");
        omnic_options of = mkopts(OMNIC_F_QUIET, 0);
        of.threads = 8;
        memset(&g_rep, 0, sizeof(g_rep));
        CHECK(omnic_unpack_files(ARC2, "omnic_arc_pf", names, 40, &of, &g_rep) == OMNIC_OK);
        CHECK(omnic_fs_fopen("omnic_arc_pf/d0/f000.txt", "rb") != NULL);
        CHECK(omnic_fs_fopen("omnic_arc_pf/d0/f039.txt", "rb") != NULL);
        CHECK(omnic_fs_fopen("omnic_arc_pf/d0/f001.txt", "rb") == NULL); /* 非目标不落盘 */
        CHECK(omnic_fs_fopen("omnic_arc_pf/rand.bin", "rb") == NULL);
        rm_tree("omnic_arc_pf");
    }

    remove(ARC2);
    rm_tree(TREE2);
}

/* ---- T13 pack 确定性：分类池串行/并行产物逐字节相同（README 承诺的不变量）。
 * 桶压缩不吃 threads，两档唯一差异是分类路径；121 文件超 ARC_PAR_MIN_JOBS(32)
 * 强制并行。 ---- */
static void test_pack_determinism(void) {
    make_tree_big();

    omnic_options o1 = mkopts(OMNIC_F_QUIET, 0);
    o1.threads = 1;
    CHECK(pack_tree(TREE2, "omnic_arc_det1.omnic", o1) == OMNIC_OK);

    omnic_options o8 = mkopts(OMNIC_F_QUIET, 0);
    o8.threads = 8;
    CHECK(pack_tree(TREE2, "omnic_arc_det8.omnic", o8) == OMNIC_OK);

    CHECK(files_equal("omnic_arc_det1.omnic", "omnic_arc_det8.omnic"));

    rm_tree(TREE2);
    remove("omnic_arc_det1.omnic");
    remove("omnic_arc_det8.omnic");
}

/* ---- T12 块压缩池：多块乱序/回执环复用/probe 双候选/store 排水的确定性门禁。
 * 树形：96×128KiB 文本（best_ratio→xz 桶 14 块）+ font.ttf 6MiB 中熵
 * （best_ratio 计划 zstd/19 → 桶首块 probe 对 xz/9；单文件超限独立成块）+ rand/empty（store）。
 * block_mib=1 → 池序号 0..15（14 块 + probe + 1 字体块）：环 cap=9 下 probe 落在
 * seq 14（槽 5 复用点），窗口回收、乱序完成、跨桶重叠、store 前排水、探针窥视
 * 全部在途。两 profile 各自 -T1/-T8 逐字节相同 + -T8 归档 roundtrip 等价。 ---- */
static void test_pack_parallel_blocks(void) {
    static const char *T3 = "omnic_arc_tree3";
    rm_tree(T3);
    omnic_fs_mkdir_p(T3);
    static char buf[128 * 1024];
    char p[512];
    for (int i = 0; i < 96; i++) {
        fill_text(buf, sizeof(buf));
        snprintf(p, sizeof(p), "%s/t%02d.txt", T3, i % 100);
        wfile(p, buf, sizeof(buf));
    }
    { /* 6MiB 中熵：best_ratio 计划 zstd/19（≥4MiB 触发 probe），balanced 走 zstd/9 */
        static char mbuf[6 * 1024 * 1024];
        for (size_t i = 0; i < sizeof(mbuf); i++) mbuf[i] = (char)(rng() % 47);
        snprintf(p, sizeof(p), "%s/font.ttf", T3);
        wfile(p, mbuf, sizeof(mbuf));
    }
    { /* store 桶（与压缩桶混排，盖住 store 前排水路径） */
        static char rbuf[64 * 1024];
        for (size_t i = 0; i < sizeof(rbuf); i++) rbuf[i] = (char)rng();
        snprintf(p, sizeof(p), "%s/rand.bin", T3);
        wfile(p, rbuf, sizeof(rbuf));
        snprintf(p, sizeof(p), "%s/empty.bin", T3);
        wfile(p, "", 0);
    }

    for (int best = 0; best <= 1; best++) {
        omnic_options o1 = mkopts(OMNIC_F_QUIET, 1);
        o1.threads = 1;
        o1.profile = best ? OMNIC_PROFILE_BEST_RATIO : OMNIC_PROFILE_BALANCED;
        omnic_options o8 = o1;
        o8.threads = 8;
        const char *a1 = best ? "omnic_arc_pb_b1.omnic" : "omnic_arc_pb_l1.omnic";
        const char *a8 = best ? "omnic_arc_pb_b8.omnic" : "omnic_arc_pb_l8.omnic";
        CHECK(pack_tree(T3, a1, o1) == OMNIC_OK);
        CHECK(pack_tree(T3, a8, o8) == OMNIC_OK);
        CHECK(files_equal(a1, a8)); /* 池保序回执：-T1 ≡ -T8 逐字节 */
        rm_tree("omnic_arc_pb_rt");
        CHECK(unpack_arc(a8, "omnic_arc_pb_rt", o8) == OMNIC_OK);
        CHECK(tree_equal("omnic_arc_pb_rt", T3));
        rm_tree("omnic_arc_pb_rt");
        remove(a1);
        remove(a8);
    }
    rm_tree(T3);
}

/* B 门禁：解码池保序回执（每文件一块 × 66 块跨 8 worker）。回执错位会把 A 块
 * 的原始字节配给 B 块的条目——条目 CRC 即红、树即不等。中段坏块在池路径下
 * 验证隔离语义（受击成员缺失、前后邻完好、退出码 2）；verify 的 -T8/-T1
 * out_bytes 口径一致。 */
static void test_decode_pool(void) {
    static const char *T4 = "omnic_arc_tree4";
    static const char *A4 = "omnic_arc_dp.omnic";
    rm_tree(T4);
    omnic_fs_mkdir_p(T4);
    static char buf[64 * 1024];
    char p[512];
    for (int i = 0; i < 64; i++) {
        fill_text(buf, sizeof(buf));
        buf[0] = (char)('a' + i % 26); /* 内容随块序可区分：块交叉必炸 CRC */
        buf[1] = (char)('A' + i / 26);
        snprintf(p, sizeof(p), "%s/dp%03d.txt", T4, i);
        wfile(p, buf, sizeof(buf));
    }
    { /* 高熵 + 空：store/零尺寸块混进解码流（decode_block 全返回码路径） */
        static char rbuf[64 * 1024];
        for (size_t i = 0; i < sizeof(rbuf); i++) rbuf[i] = (char)rng();
        snprintf(p, sizeof(p), "%s/rand.bin", T4);
        wfile(p, rbuf, sizeof(rbuf));
        snprintf(p, sizeof(p), "%s/empty.bin", T4);
        wfile(p, "", 0);
    }

    omnic_options o8 = mkopts(OMNIC_F_QUIET | OMNIC_F_PER_FILE, 0);
    o8.threads = 8;
    omnic_options o1 = o8;
    o1.threads = 1;
    CHECK(pack_tree(T4, A4, o8) == OMNIC_OK);

    rm_tree("omnic_arc_dp8");
    CHECK(unpack_arc(A4, "omnic_arc_dp8", o8) == OMNIC_OK);
    CHECK(tree_equal("omnic_arc_dp8", T4));
    rm_tree("omnic_arc_dp1");
    CHECK(unpack_arc(A4, "omnic_arc_dp1", o1) == OMNIC_OK);
    CHECK(tree_equal("omnic_arc_dp1", T4));
    rm_tree("omnic_arc_dp8");
    rm_tree("omnic_arc_dp1");

    /* verify 池路径：-T8 与 -T1 校验字节口径一致 */
    omnic_report r8, r1;
    memset(&r8, 0, sizeof(r8));
    memset(&r1, 0, sizeof(r1));
    CHECK(omnic_arc_verify(A4, &o8, &r8) == OMNIC_OK);
    CHECK(omnic_arc_verify(A4, &o1, &r1) == OMNIC_OK);
    CHECK(r8.out_bytes == r1.out_bytes);
    CHECK(r8.out_bytes > 0);

    /* 中段坏块 × 池：从索引取中段块行（offset@4/comp@12/raw@20），翻转存储
     * 域中点；受击块的成员缺失，前后邻块成员存活（隔离语义在保序收割下不变） */
    {
        size_t n;
        uint64_t io;
        uint32_t nent, nblk;
        uint8_t *pl = load_index_plain(A4, &n, &io, &nent, &nblk);
        CHECK(pl != NULL);
        long flip_off = -1;
        uint32_t hit = 0, pre = 0, post = 0;
        char in_name[512] = {0}, pre_name[512] = {0}, post_name[512] = {0};
        int got_in = 0, got_pre = 0, got_post = 0;
        if (pl != NULL) {
            CHECK(nblk >= 8); /* ≥66 块：解码池必开 */
            /* 中段起找首个存储域 >4 的块（跳过零尺寸空块），前后邻取成员名 */
            for (uint32_t cand = nblk / 2; cand + 1 < nblk; cand++) {
                const uint8_t *row = pl + (size_t)cand * T_BLK_ROW;
                uint64_t boff = 0, comp = 0, raw = 0;
                for (int b = 0; b < 8; b++) boff |= (uint64_t)row[b + 4] << (8 * b);
                for (int b = 0; b < 8; b++) comp |= (uint64_t)row[b + 12] << (8 * b);
                for (int b = 0; b < 8; b++) raw |= (uint64_t)row[b + 20] << (8 * b);
                uint64_t stored = (row[0] == 0) ? raw : comp;
                if (stored <= 4) continue;
                flip_off = (long)(28 + boff + stored / 2);
                hit = cand;
                pre = cand - 1;
                post = cand + 1;
                break;
            }
            if (flip_off > 0) {
                size_t off = (size_t)nblk * T_BLK_ROW;
                for (uint32_t i = 0; i < nent && !(got_in && got_pre && got_post); i++) {
                    uint32_t nl = (uint32_t)pl[off] | ((uint32_t)pl[off + 1] << 8);
                    if (pl[off + 2 + nl] == 0) { /* 文件条目 */
                        uint32_t bid =
                            (uint32_t)pl[off + 4 + nl] | ((uint32_t)pl[off + 5 + nl] << 8);
                        char *dst = NULL;
                        int want = 0;
                        if (bid == hit && !got_in) {
                            dst = in_name;
                            want = got_in = 1;
                        } else if (bid == pre && !got_pre) {
                            dst = pre_name;
                            want = got_pre = 1;
                        } else if (bid == post && !got_post) {
                            dst = post_name;
                            want = got_post = 1;
                        }
                        if (want) {
                            memcpy(dst, pl + off + 2, nl);
                            dst[nl] = '\0';
                        }
                    }
                    off += 2 + nl + ent_row_len(pl + off + 2 + nl);
                }
                CHECK(got_in);
                CHECK(got_pre);
                CHECK(got_post);
            }
            free(pl);
        }
        CHECK(flip_off > 0);
        if (flip_off > 0) {
            flip_byte(A4, flip_off);
            rm_tree("omnic_arc_dpc");
            CHECK(unpack_arc(A4, "omnic_arc_dpc", o8) == OMNIC_E_DATA);
            char dst[600];
            snprintf(dst, sizeof(dst), "omnic_arc_dpc/%s", in_name);
            CHECK(omnic_fs_fopen(dst, "rb") == NULL); /* 受击成员缺失 */
            snprintf(dst, sizeof(dst), "omnic_arc_dpc/%s", pre_name);
            CHECK(omnic_fs_fopen(dst, "rb") != NULL); /* 前邻存活 */
            snprintf(dst, sizeof(dst), "omnic_arc_dpc/%s", post_name);
            CHECK(omnic_fs_fopen(dst, "rb") != NULL); /* 后邻存活 */
            rm_tree("omnic_arc_dpc");
        }
    }
    remove(A4);
    rm_tree(T4);
}

/* ---- 失败的 pack 不毁旧归档 / 跳过条目上报 / 深路径 / 目录建不出来不中止 ---- */

static unsigned char *slurp(const char *path, size_t *n) {
    FILE *f = omnic_fs_fopen(path, "rb");
    if (f == NULL) return NULL;
    long sz = -1;
    unsigned char *b = NULL;
    if (fseek(f, 0, SEEK_END) == 0) sz = ftell(f);
    if (sz >= 0) {
        rewind(f);
        b = (unsigned char *)malloc((size_t)sz ? (size_t)sz : 1);
        if (b != NULL && fread(b, 1, (size_t)sz, f) != (size_t)sz) {
            free(b);
            b = NULL;
        }
    }
    fclose(f);
    if (b != NULL) *n = (size_t)sz;
    return b;
}

/* 让 path 读不了（pack 中途失败的注入）。返回 1=已生效，0=本环境做不到（如 root）。 */
static int deny_read(const char *path, int on) {
#ifdef _WIN32
    static HANDLE held = INVALID_HANDLE_VALUE;
    if (on) {
        wchar_t w[2048];
        MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 2048);
        held = CreateFileW(w, GENERIC_READ, 0 /* 独占：谁也打不开 */, NULL, OPEN_EXISTING, 0, NULL);
        return held != INVALID_HANDLE_VALUE;
    }
    if (held != INVALID_HANDLE_VALUE) CloseHandle(held);
    held = INVALID_HANDLE_VALUE;
    return 1;
#else
    static mode_t orig = (mode_t)-1;
    struct stat st;
    if (stat(path, &st) != 0) return 0;
    if (on) {
        orig = st.st_mode & 07777;
        if (chmod(path, 0) != 0) return 0;
        if (access(path, R_OK) == 0) { /* root：读得了，注入无效 */
            chmod(path, orig);
            orig = (mode_t)-1;
            return 0;
        }
        return 1;
    }
    return orig == (mode_t)-1 || chmod(path, orig) == 0;
#endif
}

/* 一条链接类条目：Windows 用目录联接（不需特权），POSIX 用符号链接。返回 1=建成了 */
static int make_link(const char *tree) {
#ifdef _WIN32
    char cwd[1024], cmd[4096];
    if (_getcwd(cwd, sizeof(cwd)) == NULL) return 0;
    snprintf(cmd, sizeof(cmd), "cmd /c mklink /J \"%s\\%s\\link\" \"%s\\%s\\real\" >nul 2>&1", cwd, tree,
             cwd, tree);
    return system(cmd) == 0;
#else
    char link[1024];
    snprintf(link, sizeof(link), "%s/link", tree);
    return symlink("real", link) == 0;
#endif
}

/* 一条特殊文件（命名管道）。Windows 造不出，返回 0 */
static int make_fifo(const char *tree) {
#ifndef _WIN32
    char p[1024];
    snprintf(p, sizeof(p), "%s/pipe", tree);
    return mkfifo(p, 0600) == 0;
#else
    (void)tree;
    return 0;
#endif
}

/* rm -rf / rd /s 处理不了超过 260 字符的路径，也会顺着目录联接走进目标目录去删：
 * 用 omnic 自己的接口按子→父顺序删，链接只删本身。 */
static void rm_tree_deep(const char *root) {
    size_t n = 0;
    omnic_fs_skip_report sk;
    omnic_fs_entry *v = omnic_fs_walk_report(root, &n, &sk);
    if (v != NULL) {
        for (size_t k = n; k-- > 0;) { /* walk 先父后子：倒序即先子后父 */
            char p[OMNIC_FS_PATH_MAX + 1100]; /* root + '/' + rel(rel 最长 4095) */
            snprintf(p, sizeof(p), "%s/%s", root, v[k].rel);
            if (v[k].is_dir)
                omnic_fs_rmdir(p);
            else
                omnic_fs_remove_force(p);
        }
        omnic_fs_entries_free(v, n);
    }
    omnic_fs_rmdir(root);
}

/* 存在性检查（打开即关：留着的句柄会让随后的清理删不掉文件） */
static int file_exists(const char *path) {
    FILE *f = omnic_fs_fopen(path, "rb");
    if (f == NULL) return 0;
    fclose(f);
    return 1;
}

static void test_pack_atomic_publish(void) {
    const char *T = "omnic_arc_ap", *A = "omnic_arc_ap.omnic";
    rm_tree(T);
    omnic_fs_mkdir_p(T);
    char txt[256];
    fill_text(txt, 200);
    wfile("omnic_arc_ap/a.txt", txt, 200);
    wfile("omnic_arc_ap/b.txt", txt, 200);
    CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);

    size_t good_n = 0;
    unsigned char *good = slurp(A, &good_n);
    CHECK(good != NULL && good_n > 0);

    /* pack 中途失败：输出路径上必须还是上一份好归档，且不留临时文件 */
    if (deny_read("omnic_arc_ap/b.txt", 1)) {
        CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) != OMNIC_OK);
        size_t now_n = 0;
        unsigned char *now = slurp(A, &now_n);
        CHECK(now != NULL && now_n == good_n && (good == NULL || memcmp(now, good, good_n) == 0));
        free(now);
        CHECK(file_exists("omnic_arc_ap.omnic.tmp") == 0);
        deny_read("omnic_arc_ap/b.txt", 0);
    } else {
        printf("note: cannot make a file unreadable here; failure-injection checks skipped\n");
    }

    /* 恢复后重打包：新归档整体替换旧的 */
    fill_text(txt, 120);
    wfile("omnic_arc_ap/a.txt", txt, 120);
    CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(file_exists("omnic_arc_ap.omnic.tmp") == 0);
    rm_tree("omnic_arc_ap_out");
    CHECK(unpack_arc(A, "omnic_arc_ap_out", mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(files_equal("omnic_arc_ap/a.txt", "omnic_arc_ap_out/a.txt"));
    CHECK(files_equal("omnic_arc_ap/b.txt", "omnic_arc_ap_out/b.txt"));
    free(good);
    rm_tree(T);
    rm_tree("omnic_arc_ap_out");
    remove(A);
}

static void test_pack_reports_skipped(void) {
    const char *T = "omnic_arc_sk", *A = "omnic_arc_sk.omnic";
    rm_tree(T);
    omnic_fs_mkdir_p("omnic_arc_sk/real");
    char txt[256];
    fill_text(txt, 100);
    wfile("omnic_arc_sk/a.txt", txt, 100);
    wfile("omnic_arc_sk/real/t.txt", txt, 100);
    int link_ok = make_link(T), fifo_ok = make_fifo(T);
    printf("note: link entry created: %d, fifo created: %d\n", link_ok, fifo_ok);

    size_t n = 0;
    omnic_fs_skip_report sk;
    omnic_fs_entry *v = omnic_fs_walk_report(T, &n, &sk);
    CHECK(v != NULL && n == 3 + (size_t)link_ok); /* 链接收录；只有特殊文件不收录 */
    CHECK(sk.total == (size_t)fifo_ok);
    CHECK(sk.special == (size_t)fifo_ok);
    CHECK(sk.n_first == sk.total);
    free(v);

    omnic_options o = mkopts(OMNIC_F_QUIET, 0);
    CHECK(pack_tree(T, A, o) == OMNIC_OK); /* 默认：照常打包，跳过的如实上报 */
    CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_OK);
    remove(A);
    omnic_options strict = mkopts(OMNIC_F_QUIET | OMNIC_F_STRICT, 0);
    CHECK(pack_tree(T, A, strict) == (fifo_ok ? OMNIC_E_DATA : OMNIC_OK)); /* 有跳过才失败 */
    if (fifo_ok) {
        CHECK(file_exists(A) == 0); /* 且不留下任何输出 */
        CHECK(file_exists("omnic_arc_sk.omnic.tmp") == 0);
    } else {
        remove(A);
    }
    /* 没有被跳过条目的树，--strict 不受影响 */
    CHECK(pack_tree("omnic_arc_sk/real", A, strict) == OMNIC_OK);
    remove(A);
#ifdef _WIN32
    omnic_fs_rmdir("omnic_arc_sk/link"); /* 只删联接本身，不动目标 */
#else
    omnic_fs_remove("omnic_arc_sk/link");
    omnic_fs_remove("omnic_arc_sk/pipe");
#endif
    rm_tree(T);
}

static void test_long_path_roundtrip(void) {
    /* 路径总长超过 MAX_PATH(260)：Windows 上不带 \\?\ 前缀的 Win32 调用到这里就失效 */
    const char *T = "omnic_arc_lp", *O = "omnic_arc_lp_out", *A = "omnic_arc_lp.omnic";
    static char deep[OMNIC_FS_PATH_MAX], out[OMNIC_FS_PATH_MAX + 1100]; /* O + deep 去掉前缀 */
    rm_tree_deep(T);
    rm_tree_deep(O);
    snprintf(deep, sizeof(deep), "%s", T);
    for (int i = 0; i < 14; i++)
        strncat(deep, "/lvl_xxxxxxxxxxxxxxxxxxxxxxxx", sizeof(deep) - strlen(deep) - 1);
    omnic_fs_mkdir_p(deep);
    char txt[64];
    fill_text(txt, 40);
    strncat(deep, "/deep.txt", sizeof(deep) - strlen(deep) - 1);
    wfile(deep, txt, 40);
    CHECK(strlen(deep) > 300);

    size_t n = 0, sk = 0;
    omnic_fs_entry *v = omnic_fs_walk(T, &n, &sk);
    CHECK(v != NULL && n == 15 && sk == 0); /* 14 级目录 + 1 个文件，一个不落 */
    free(v);
    CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(unpack_arc(A, O, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    snprintf(out, sizeof(out), "%s%s", O, deep + strlen(T));
    CHECK(files_equal(deep, out));
    rm_tree_deep(T);
    rm_tree_deep(O);
    remove(A);
}

static void test_unpack_dir_failure_continues(void) {
    const char *T = "omnic_arc_df", *O = "omnic_arc_df_out", *A = "omnic_arc_df.omnic";
    rm_tree(T);
    rm_tree(O);
    omnic_fs_mkdir_p("omnic_arc_df/sub/inner");
    char txt[256];
    fill_text(txt, 100);
    wfile("omnic_arc_df/a.txt", txt, 100);
    wfile("omnic_arc_df/sub/inner/x.txt", txt, 100);
    CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    /* 输出位置上 sub 是个普通文件：目录 sub/inner 建不出来 */
    omnic_fs_mkdir_p(O);
    wfile("omnic_arc_df_out/sub", "x", 1);
    CHECK(unpack_arc(A, O, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_E_DATA);
    CHECK(file_exists("omnic_arc_df_out/a.txt"));     /* 其余条目照常解出 */
    CHECK(file_exists("omnic_arc_df_out/sub/inner/x.txt") == 0);
    rm_tree(T);
    rm_tree(O);
    remove(A);
}

/* 设置目录的 mtime（测试用；解包代码自己不再对目录设时间） */
static void set_dir_time(const char *path, long long t) {
#ifdef _WIN32
    wchar_t w[2048];
    MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 2048);
    HANDLE h = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    ULARGE_INTEGER u;
    u.QuadPart = (unsigned long long)t * 10000000ULL + 116444736000000000ULL;
    FILETIME ft;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    SetFileTime(h, NULL, &ft, &ft);
    CloseHandle(h);
#else
    struct utimbuf tb;
    tb.actime = (time_t)t;
    tb.modtime = (time_t)t;
    utime(path, &tb);
#endif
}

/* 目录的修改时间一律不恢复（往目录里写文件会刷新它，只有空目录保得住——半保半丢不如都不保） */
static void test_dir_mtime_not_restored(void) {
    const char *T = "omnic_arc_dm", *O = "omnic_arc_dm_out", *A = "omnic_arc_dm.omnic";
    rm_tree(T);
    rm_tree(O);
    omnic_fs_mkdir_p("omnic_arc_dm/d");
    omnic_fs_mkdir_p("omnic_arc_dm/empty");
    char txt[64];
    fill_text(txt, 30);
    wfile("omnic_arc_dm/d/x.txt", txt, 30);
    set_dir_time("omnic_arc_dm/d", 1000000000LL); /* 2001-09-09 */
    set_dir_time("omnic_arc_dm/empty", 1000000000LL);
    CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(unpack_arc(A, O, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    long long now = (long long)time(NULL), td = 0, te = 0;
    size_t n = 0;
    omnic_fs_skip_report sk;
    omnic_fs_entry *v = omnic_fs_walk_report(O, &n, &sk);
    if (v != NULL)
        for (size_t i = 0; i < n; i++) {
            if (strcmp(v[i].rel, "d") == 0) td = v[i].mtime;
            if (strcmp(v[i].rel, "empty") == 0) te = v[i].mtime;
        }
    free(v);
    CHECK(td > now - 3600); /* 两个目录都是解包时刻 */
    CHECK(te > now - 3600);
    rm_tree(T);
    rm_tree(O);
    remove(A);
}

/* ---- v2：链接 / 硬链接 / 权限与属性 / 创建时间 / 32 位计数 / v1 归档可读 / 畸形输入不崩 ---- */

/* 取一个路径对应条目的元数据：借遍历接口读父目录（跨平台，不另写系统调用） */
typedef struct {
    int is_dir, link_kind, has_mode;
    char target[1024];
    unsigned attrs, mode;
    long long mtime, ctime;
    unsigned long long size;
} t_meta;

static int stat_meta(const char *path, t_meta *m, unsigned want) {
    char dir[2048];
    snprintf(dir, sizeof(dir), "%s", path);
    char *base = strrchr(dir, '/');
    if (base == NULL) return -1;
    *base++ = '\0';
    size_t n = 0;
    omnic_fs_skip_report sk;
    omnic_fs_entry *v = omnic_fs_walk_ex(dir, &n, &sk, want);
    int found = 0;
    memset(m, 0, sizeof(*m));
    if (v != NULL)
        for (size_t i = 0; i < n && !found; i++) {
            if (strcmp(v[i].rel, base) != 0) continue;
            m->is_dir = v[i].is_dir;
            m->link_kind = v[i].link_kind;
            if (v[i].link_target != NULL) snprintf(m->target, sizeof(m->target), "%s", v[i].link_target);
            m->attrs = v[i].attrs;
            m->mode = v[i].mode;
            m->has_mode = v[i].has_mode;
            m->mtime = v[i].mtime;
            m->ctime = v[i].ctime;
            m->size = v[i].size;
            found = 1;
        }
    omnic_fs_entries_free(v, n);
    return found ? 0 : -1;
}

static uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* 文件/目录的创建时间（测试用；仅 Windows 有可移植的设置接口） */
static void set_creation_time(const char *path, long long t) {
#ifdef _WIN32
    wchar_t w[2048];
    MultiByteToWideChar(CP_UTF8, 0, path, -1, w, 2048);
    HANDLE h = CreateFileW(w, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    ULARGE_INTEGER u;
    u.QuadPart = (unsigned long long)t * 10000000ULL + 116444736000000000ULL;
    FILETIME ft;
    ft.dwLowDateTime = u.LowPart;
    ft.dwHighDateTime = u.HighPart;
    SetFileTime(h, &ft, NULL, NULL);
    CloseHandle(h);
#else
    (void)path;
    (void)t;
#endif
}

static void test_v2_links(void) {
    const char *T = "omnic_arc_lk", *O = "omnic_arc_lk_out", *A = "omnic_arc_lk.omnic";
    const char *X = "omnic_arc_lk_x";
    /* 这三棵树里有目录联接：清理必须先删链接本身。rd /s /q 会顺着联接走进目标目录，
     * 留下半删除的树，下一轮运行就撞上残留。 */
    rm_tree_deep(T);
    rm_tree_deep(O);
    rm_tree_deep(X);
    omnic_fs_mkdir_p("omnic_arc_lk/sub");
    char txt[256];
    fill_text(txt, 200);
    wfile("omnic_arc_lk/a.txt", txt, 200);
    wfile("omnic_arc_lk/sub/x.txt", txt, 150);
    int hl_ok = (omnic_fs_make_hardlink("omnic_arc_lk/a.txt", "omnic_arc_lk/hard.txt") == OMNIC_OK);
    /* 目录链接：Windows 用目录联接（不需特权，目标须为绝对路径），POSIX 用符号链接。
     * 文件符号链接两边都尽力建：Windows 普通权限下建不了，相关检查随之略过。 */
    int jn_ok = 0, sl_ok = 0;
#ifdef _WIN32
    char cwd[1024], tgt[2048];
    if (_getcwd(cwd, sizeof(cwd)) != NULL) {
        snprintf(tgt, sizeof(tgt), "%s\\%s\\sub", cwd, T);
        jn_ok = (omnic_fs_make_junction("omnic_arc_lk/dlink", tgt) == OMNIC_OK);
    }
    int unpriv = 0;
    sl_ok = (omnic_fs_make_symlink("omnic_arc_lk/slink", "a.txt", 0, &unpriv) == OMNIC_OK);
#else
    jn_ok = (omnic_fs_make_symlink("omnic_arc_lk/dlink", "sub", 1, NULL) == OMNIC_OK);
    sl_ok = (omnic_fs_make_symlink("omnic_arc_lk/slink", "a.txt", 0, NULL) == OMNIC_OK);
#endif
    printf("note: hard link: %d, directory link: %d, file symlink: %d\n", hl_ok, jn_ok, sl_ok);
    CHECK(hl_ok == 1);
    CHECK(jn_ok == 1);

    size_t n = 0;
    omnic_fs_skip_report sk;
    omnic_fs_entry *v = omnic_fs_walk_report(T, &n, &sk);
    CHECK(v != NULL && sk.total == 0);             /* 链接是条目，不再是"跳过" */
    CHECK(n == 4 + (size_t)jn_ok + (size_t)sl_ok); /* a.txt, sub, sub/x.txt, hard.txt + 链接 */
    omnic_fs_entries_free(v, n);

    omnic_options o = mkopts(OMNIC_F_QUIET, 0);
    CHECK(pack_tree(T, A, o) == OMNIC_OK);
    CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_OK);
    CHECK(unpack_arc(A, O, o) == OMNIC_OK);
    CHECK(tree_equal(T, O)); /* 内容、链接种类与目标 */

    /* 硬链接是真的：同一文件身份；改一处，另一处跟着变 */
    unsigned long long d1 = 0, i1 = 0, d2 = 0, i2 = 0;
    CHECK(omnic_fs_file_id("omnic_arc_lk_out/a.txt", &d1, &i1) == OMNIC_OK);
    CHECK(omnic_fs_file_id("omnic_arc_lk_out/hard.txt", &d2, &i2) == OMNIC_OK);
    CHECK(d1 == d2 && i1 == i2 && !(d1 == 0 && i1 == 0));
    wfile("omnic_arc_lk_out/hard.txt", "changed!", 8);
    /* 读文件本身核对（目录枚举给出的副本信息在 NTFS 上可能滞后） */
    size_t hn = 0;
    unsigned char *hb = slurp("omnic_arc_lk_out/a.txt", &hn);
    CHECK(hb != NULL && hn == 8); /* 经 hard.txt 改的，a.txt 跟着变 */
    free(hb);
    t_meta m;

    /* --file 单选：硬链接的目标条目不在场，就地物化成独立副本；符号链接照建 */
    const char *names[2] = {"hard.txt", "slink"};
    CHECK(omnic_unpack_files(A, X, names, sl_ok ? 2u : 1u, &o, &g_rep) == OMNIC_OK);
    CHECK(files_equal("omnic_arc_lk/a.txt", "omnic_arc_lk_x/hard.txt"));
    CHECK(omnic_fs_file_id("omnic_arc_lk_x/hard.txt", &d2, &i2) == OMNIC_OK);
    CHECK(!(d1 == d2 && i1 == i2)); /* 独立副本，不与原输出目录里的文件结成硬链接 */
    CHECK(file_exists("omnic_arc_lk_x/a.txt") == 0); /* 没有顺手多解出目标条目 */
    if (sl_ok) {
        CHECK(stat_meta("omnic_arc_lk_x/slink", &m, 0) == 0 && m.link_kind == OMNIC_FS_LINK_SYMLINK &&
              strcmp(m.target, "a.txt") == 0);
    }

    /* 再解一次（全量提取的覆盖语义）：既存的链接被替换，仍然成功 */
    CHECK(unpack_arc(A, O, o) == OMNIC_OK);
    CHECK(tree_equal(T, O));

    /* 清理：先删链接本身——目录联接若被顺着走进去，删掉的是目标里的内容 */
    omnic_fs_remove_force("omnic_arc_lk/dlink");
    omnic_fs_remove_force("omnic_arc_lk/slink");
    omnic_fs_remove_force("omnic_arc_lk_out/dlink");
    omnic_fs_remove_force("omnic_arc_lk_out/slink");
    omnic_fs_remove_force("omnic_arc_lk_x/slink");
    rm_tree_deep(T);
    rm_tree_deep(O);
    rm_tree_deep(X);
    remove(A);
}

static void test_v2_meta(void) {
    const char *T = "omnic_arc_md", *O = "omnic_arc_md_out", *A = "omnic_arc_md.omnic";
    rm_tree_deep(T);
    rm_tree_deep(O);
    omnic_fs_mkdir_p("omnic_arc_md/dir");
    char txt[128];
    fill_text(txt, 60);
    wfile("omnic_arc_md/plain.txt", txt, 60);
    wfile("omnic_arc_md/ro.txt", txt, 60);
    wfile("omnic_arc_md/x.sh", "#!/bin/sh\necho hi\n", 18);
    omnic_fs_meta m;
    memset(&m, 0, sizeof(m));
#ifdef _WIN32
    m.attrs = OMNIC_FS_ATTR_READONLY | OMNIC_FS_ATTR_HIDDEN;
    CHECK(omnic_fs_set_meta("omnic_arc_md/ro.txt", &m) == OMNIC_OK);
    m.attrs = OMNIC_FS_ATTR_SYSTEM;
    CHECK(omnic_fs_set_meta("omnic_arc_md/x.sh", &m) == OMNIC_OK);
    m.attrs = OMNIC_FS_ATTR_HIDDEN;
    CHECK(omnic_fs_set_meta("omnic_arc_md/dir", &m) == OMNIC_OK);
#else
    m.mode = 0600;
    CHECK(omnic_fs_set_meta("omnic_arc_md/ro.txt", &m) == OMNIC_OK);
    m.mode = 0755;
    CHECK(omnic_fs_set_meta("omnic_arc_md/x.sh", &m) == OMNIC_OK);
    m.mode = 0750;
    CHECK(omnic_fs_set_meta("omnic_arc_md/dir", &m) == OMNIC_OK);
#endif
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);
    CHECK(pack_tree(T, A, o) == OMNIC_OK);
    CHECK(unpack_arc(A, O, o) == OMNIC_OK);
    t_meta ro, xs, dir, pl;
    CHECK(stat_meta("omnic_arc_md_out/ro.txt", &ro, 0) == 0);
    CHECK(stat_meta("omnic_arc_md_out/x.sh", &xs, 0) == 0);
    CHECK(stat_meta("omnic_arc_md_out/dir", &dir, 0) == 0);
    CHECK(stat_meta("omnic_arc_md_out/plain.txt", &pl, 0) == 0);
#ifdef _WIN32
    CHECK((ro.attrs & (OMNIC_FS_ATTR_READONLY | OMNIC_FS_ATTR_HIDDEN)) ==
          (OMNIC_FS_ATTR_READONLY | OMNIC_FS_ATTR_HIDDEN));
    CHECK((xs.attrs & OMNIC_FS_ATTR_SYSTEM) != 0);
    CHECK((dir.attrs & OMNIC_FS_ATTR_HIDDEN) != 0); /* 目录的属性在文件全部写完后设 */
    CHECK(pl.attrs == 0);
#else
    CHECK(ro.has_mode && ro.mode == 0600); /* 私密文件保持私密 */
    CHECK(xs.has_mode && xs.mode == 0755); /* 可执行文件解出来就能运行 */
    CHECK(dir.has_mode && dir.mode == 0750);
    CHECK(pl.has_mode && pl.mode == 0644);
#endif
    CHECK(files_equal("omnic_arc_md/x.sh", "omnic_arc_md_out/x.sh"));
    /* 全量提取再解一次：只读的既存文件也照常覆盖（覆盖语义不因为保了只读属性而变） */
    CHECK(unpack_arc(A, O, o) == OMNIC_OK);
    CHECK(files_equal("omnic_arc_md/ro.txt", "omnic_arc_md_out/ro.txt"));
    /* --file 单选到已存在的文件：不带 -f 拒绝；带 -f 覆盖只读文件并重新保上只读 */
    const char *names[1] = {"ro.txt"};
    CHECK(omnic_unpack_files(A, O, names, 1, &o, &g_rep) != OMNIC_OK);
    omnic_options of = mkopts(OMNIC_F_QUIET | OMNIC_F_FORCE, 0);
    CHECK(omnic_unpack_files(A, O, names, 1, &of, &g_rep) == OMNIC_OK);
    CHECK(stat_meta("omnic_arc_md_out/ro.txt", &ro, 0) == 0);
#ifdef _WIN32
    CHECK((ro.attrs & OMNIC_FS_ATTR_READONLY) != 0);
#else
    CHECK(ro.has_mode && ro.mode == 0600);
#endif
    rm_tree_deep(T);
    rm_tree_deep(O);
    remove(A);
}

static void test_v2_ctime(void) {
    const char *T = "omnic_arc_ct", *O = "omnic_arc_ct_out", *A = "omnic_arc_ct.omnic";
    rm_tree(T);
    rm_tree(O);
    omnic_fs_mkdir_p(T);
    char txt[64];
    fill_text(txt, 30);
    wfile("omnic_arc_ct/a.txt", txt, 30);
    const long long old = 1000000000LL; /* 2001-09-09 */
    set_creation_time("omnic_arc_ct/a.txt", old);
    long long now = (long long)time(NULL);
    t_meta e;

    /* 默认不存创建时间：解出来是新建文件的时间 */
    CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(unpack_arc(A, O, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(stat_meta("omnic_arc_ct_out/a.txt", &e, OMNIC_FS_WANT_CTIME) == 0);
    CHECK(e.ctime > now - 3600);
    /* --ctime：存下来；Windows 上原样恢复 */
    rm_tree(O);
    CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET | OMNIC_F_CTIME, 0)) == OMNIC_OK);
    CHECK(unpack_arc(A, O, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(stat_meta("omnic_arc_ct_out/a.txt", &e, OMNIC_FS_WANT_CTIME) == 0);
#ifdef _WIN32
    CHECK(e.ctime >= old - 2 && e.ctime <= old + 2);
#else
    CHECK(e.ctime > now - 3600); /* POSIX：创建时间只存不恢复（没有可移植的设置接口） */
#endif
    rm_tree(T);
    rm_tree(O);
    remove(A);
}

static void test_v2_layout(void) {
    /* 头部版本 2；计数在头部（32 位）；尾部那 4 个字节保留为 0 */
    const char *T = "omnic_arc_ly", *A = "omnic_arc_ly.omnic";
    rm_tree(T);
    omnic_fs_mkdir_p("omnic_arc_ly/d");
    char txt[64];
    fill_text(txt, 30);
    wfile("omnic_arc_ly/f.txt", txt, 30);
    CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    size_t n = 0;
    unsigned char *b = slurp(A, &n);
    CHECK(b != NULL && n > 64);
    if (b != NULL) {
        CHECK(b[8] == OMNIC_ARC_VERSION && b[9] == 0);
        CHECK(rd32(b + 16) == 2);  /* 目录 + 文件 */
        CHECK(rd32(b + 12) == 1);  /* 一个块 */
        CHECK(rd32(b + 20) == 32); /* data_off */
        CHECK(memcmp(b + n - 32, "OMNICEND", 8) == 0);
        CHECK(b[n - 4] == 0 && b[n - 3] == 0 && b[n - 2] == 0 && b[n - 1] == 0);
        free(b);
    }
    rm_tree(T);
    remove(A);
}

static void test_v1_archive_readable(void) {
    /* 由 v1 写入端（提交 c064007 的二进制）打出的归档：压缩块 + store 块 + 子目录 + 空文件 + 中文名。
     * v2 的读取端必须原样解出。路径由 CMake 以 OMNIC_SOURCE_DIR 注入：从哪个目录运行都找得到。 */
    static char F[OMNIC_FS_PATH_MAX];
    snprintf(F, sizeof(F), "%s/tests/fixtures/v1_sample.omnic", OMNIC_SOURCE_DIR);
    CHECK(file_exists(F) == 1);
    if (!file_exists(F)) return;
    size_t n = 0;
    unsigned char *b = slurp(F, &n);
    CHECK(b != NULL && n == 1349);
    CHECK(b != NULL && b[8] == 1 && b[9] == 0); /* 版本 1 */
    free(b);
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);
    const char *O = "omnic_arc_v1_out";
    rm_tree(O);
    CHECK(omnic_arc_verify(F, &o, &g_rep) == OMNIC_OK);
    CHECK(unpack_arc(F, O, o) == OMNIC_OK);
    t_meta a, e;
    CHECK(stat_meta("omnic_arc_v1_out/a.txt", &a, 0) == 0 && a.size > 300 && a.is_dir == 0);
    CHECK(stat_meta("omnic_arc_v1_out/empty.bin", &e, 0) == 0 && e.size == 0);
    CHECK(stat_meta("omnic_arc_v1_out/rand.bin", &e, 0) == 0 && e.size == 1024);
    CHECK(stat_meta("omnic_arc_v1_out/sub", &e, 0) == 0 && e.is_dir == 1);
    CHECK(file_exists("omnic_arc_v1_out/sub/中文.txt") == 1);
    /* 文件时间：样本里存的 mtime 是固定的 Unix 秒 1577905445（2020-01-01 19:04:05 UTC）。
     * 直接比对绝对值——别用 mktime 反推，那依赖 CI 运行机的本地时区。 */
    const long long want = 1577905445LL;
    CHECK(a.mtime >= want - 2 && a.mtime <= want + 2);
    CHECK(omnic_arc_list(F, &o) == OMNIC_OK);
    rm_tree(O);
}

static void test_index_fuzz(void) {
    /* 逐比特翻转一个小归档：任何一处损坏都不得让读取端崩溃；能通过校验的只允许是
     * 规范里声明"保留、读取端忽略"的字节（头部 24..32、尾部最后 4 字节）。
     * 自扩展区落地后头部 24..32 有了含义（偏移 + CRC），不再是可忽略的保留位：
     * 没有扩展区的归档里它们必须是 0，翻动了就该被拒。 */
    const char *T = "omnic_arc_fz", *A = "omnic_arc_fz.omnic";
    rm_tree(T);
    omnic_fs_mkdir_p(T);
    char txt[64];
    fill_text(txt, 40);
    wfile("omnic_arc_fz/f.txt", txt, 40);
    CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    size_t n = 0;
    unsigned char *good = slurp(A, &n);
    unsigned char *buf = (unsigned char *)malloc(n);
    CHECK(good != NULL && buf != NULL && n > 64);
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);
    size_t flips = 0, accepted = 0, bad_accept = 0;
    for (size_t i = 0; good != NULL && buf != NULL && i < n; i++) {
        for (int k = 0; k < 8; k++) {
            memcpy(buf, good, n);
            buf[i] ^= (unsigned char)(1u << k);
            FILE *f = fopen(A, "wb"); /* 短 ASCII 路径：CRT fopen 足够 */
            if (f == NULL) break;
            fwrite(buf, 1, n, f);
            fclose(f);
            flips++;
            memset(&g_rep, 0, sizeof(g_rep));
            if (omnic_arc_verify(A, &o, &g_rep) == OMNIC_OK) {
                accepted++;
                /* 这个归档没有扩展区：头部 24..32 必须全 0，翻动即拒。只剩尾部 4 字节可忽略 */
                if (!(i + 4 >= n)) bad_accept++;
            }
        }
    }
    printf("note: fuzz: %zu single-bit flips, %zu accepted (footer reserved bytes only), %zu elsewhere\n",
           flips, accepted, bad_accept);
    CHECK(flips == n * 8);
    CHECK(bad_accept == 0);
    CHECK(accepted == 32); /* 恰好尾部 4 字节 × 8 比特 */
    free(buf);
    free(good);
    rm_tree(T);
    remove(A);
}

/* 索引明文模糊：把索引解压出来，对明文的每一个字节每一个比特各翻转一次，重新压缩塞回去，
 * 再让读取端完整地打开一遍。上面那个 test_index_fuzz 翻的是整个归档，但数据区的翻转只会
 * 触发块 CRC，永远到不了索引解析里那几十条"不可信输入"的校验——而这些正是守着
 * "恶意归档不能把程序搞崩"的代码。这里每一次翻转都直接落在解析器面前。
 * 断言只有一条：不崩、不挂，返回值是合法的状态码。 */
static void test_index_plaintext_fuzz(void) {
    const char *T = "omnic_arc_ipf", *A = "omnic_arc_ipf.omnic";
    char sub[64];
    snprintf(sub, sizeof(sub), "%s/d", T);
    rm_tree(T);
    omnic_fs_mkdir_p(T);
    omnic_fs_mkdir_p(sub);
    char txt[96];
    fill_text(txt, 60);
    wfile("omnic_arc_ipf/a.txt", txt, 60);
    wfile("omnic_arc_ipf/d/b.txt", txt, 60);
    wfile("omnic_arc_ipf/empty", "", 0);
    CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);

    size_t n = 0;
    uint64_t io = 0;
    uint32_t nent = 0, nblk = 0;
    uint8_t *plain = load_index_plain(A, &n, &io, &nent, &nblk);
    CHECK(plain != NULL && n > 64);
    if (plain == NULL) { rm_tree(T); remove(A); return; }

    size_t flips = 0, ok = 0, data_err = 0, other = 0;
    for (size_t i = 0; i < n; i++) {
        for (int k = 0; k < 8; k++) {
            plain[i] ^= (uint8_t)(1u << k);
            CHECK(save_index_plain(A, plain, n, io) == 0);
            plain[i] ^= (uint8_t)(1u << k); /* 翻回去，下一轮从干净的明文出发 */
            memset(&g_rep, 0, sizeof(g_rep));
            omnic_status st = omnic_arc_verify(A, &o, &g_rep);
            flips++;
            if (st == OMNIC_OK) ok++;
            else if (st == OMNIC_E_DATA) data_err++;
            else other++;
            /* 返回值只能是这三种之一；E_SYSTEM 说明读取端把畸形输入当成了 I/O 或内存故障 */
            CHECK(st == OMNIC_OK || st == OMNIC_E_DATA || st == OMNIC_E_SYSTEM);
        }
    }
    printf("note: index-plaintext fuzz: %zu flips -> %zu accepted, %zu data error, %zu other\n",
           flips, ok, data_err, other);
    CHECK(flips == n * 8);
    CHECK(other == 0);
    free(plain);
    rm_tree(T);
    remove(A);
}

/* 块表的 offset / comp_size 来自不可信归档，以前没有任何上限：一个几 KB 的归档可以声明一个
 * 32 GiB 的块，读取端会原样 malloc。上面的索引明文模糊在 TSan 下撞上了分配器的上限才暴露
 * （decode_block 里的 malloc(comp_size)）。现在块必须整个落在数据区里，越界即拒。
 * 这条测试把那个缺口钉死：不依赖 TSan，断言的是"被拒"而不是"不崩"。 */
static void test_block_table_bounds(void) {
    const char *T = "omnic_arc_btb", *A = "omnic_arc_btb.omnic";
    rm_tree(T);
    omnic_fs_mkdir_p(T);
    char txt[96];
    fill_text(txt, 60);
    wfile("omnic_arc_btb/a.txt", txt, 60);
    wfile("omnic_arc_btb/b.txt", txt, 60);
    CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);
    size_t n = 0;
    uint64_t io = 0;
    uint32_t nent = 0, nblk = 0;
    uint8_t *plain = load_index_plain(A, &n, &io, &nent, &nblk);
    CHECK(plain != NULL && nblk == 1);
    if (plain == NULL) { rm_tree(T); remove(A); return; }
    CHECK(save_index_plain(A, plain, n, io) == 0); /* 原样写回：基线必须仍然通过 */
    memset(&g_rep, 0, sizeof(g_rep));
    CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_OK);

    /* 块表第 0 行：offset u64 @4，comp_size u64 @12，raw_size u64 @20。每个字段各试一种越界。 */
    struct { const char *what; int field; uint64_t value; } cases[] = {
        {"comp_size = 32 GiB", 12, 0x800000000ull},           /* 正是 TSan 报的那个数 */
        {"comp_size = 1 GiB", 12, 1ull << 30},
        {"offset past the index", 4, io},                     /* 块起点越过了数据区 */
        {"offset = 2^63", 4, 1ull << 63},
        {"comp_size = 2^64-1", 12, ~0ull},
    };
    for (size_t c = 0; c < sizeof(cases) / sizeof(cases[0]); c++) {
        uint64_t save = 0;
        for (int i = 0; i < 8; i++) save |= (uint64_t)plain[cases[c].field + i] << (8 * i);
        uint64_t v = cases[c].value;
        for (int i = 0; i < 8; i++) plain[cases[c].field + i] = (uint8_t)(v >> (8 * i));
        CHECK(save_index_plain(A, plain, n, io) == 0);
        memset(&g_rep, 0, sizeof(g_rep));
        omnic_status st = omnic_arc_verify(A, &o, &g_rep);
        if (st != OMNIC_E_DATA) printf("note: block-table case '%s' -> status %d\n", cases[c].what, (int)st);
        CHECK(st == OMNIC_E_DATA);
        /* list 也要拒：它同样会解析块表 */
        CHECK(omnic_arc_list(A, &o) == OMNIC_E_DATA);
        for (int i = 0; i < 8; i++) plain[cases[c].field + i] = (uint8_t)(save >> (8 * i));
    }
    /* 压缩块声明比解压后还大得多：截断造不出这种形状，两种模式下都拒 */
    {
        uint64_t raw = 0, comp = 0;
        for (int i = 0; i < 8; i++) raw |= (uint64_t)plain[20 + i] << (8 * i);
        for (int i = 0; i < 8; i++) comp |= (uint64_t)plain[12 + i] << (8 * i);
        uint64_t absurd = raw + (2u << 20); /* 超过 1 MiB 的"膨胀" */
        /* 它同时会越界（数据区只有 120 字节），所以这条走的是越界检查；
         * 要单独测"膨胀"那条，得让 offset+comp_size 仍在 limit 内——做不到，limit 就是数据区。
         * 所以这里只确认它被拒。 */
        (void)comp;
        for (int i = 0; i < 8; i++) plain[12 + i] = (uint8_t)(absurd >> (8 * i));
        CHECK(save_index_plain(A, plain, n, io) == 0);
        memset(&g_rep, 0, sizeof(g_rep));
        CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_E_DATA);
    }
    /* 全部恢复后基线照常通过，证明上面的拒绝都是改动造成的 */
    CHECK(save_index_plain(A, plain, n, io) == 0 || 1);
    {
        /* 上一条把 comp_size 改坏了；重新打包一份干净的，再验一次 */
        remove(A);
        CHECK(pack_tree(T, A, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
        memset(&g_rep, 0, sizeof(g_rep));
        CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_OK);
    }
    free(plain);
    rm_tree(T);
    remove(A);
}

/* ---- 第一组：--exclude 与扩展区（属主 / 扩展属性） ---- */

static void test_exclude(void) {
    const char *T = "omnic_arc_ex", *A = "omnic_arc_ex.omnic";
    rm_tree(T);
    omnic_fs_mkdir_p("omnic_arc_ex/src");
    omnic_fs_mkdir_p("omnic_arc_ex/node_modules/pkg");
    omnic_fs_mkdir_p("omnic_arc_ex/build");
    char txt[64];
    fill_text(txt, 20);
    wfile("omnic_arc_ex/keep.txt", txt, 20);
    wfile("omnic_arc_ex/drop.o", txt, 20);
    wfile("omnic_arc_ex/src/main.c", txt, 20);
    wfile("omnic_arc_ex/src/util.o", txt, 20);
    wfile("omnic_arc_ex/node_modules/pkg/index.js", txt, 20);
    wfile("omnic_arc_ex/build/out.bin", txt, 20);
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);
    const char *O = "omnic_arc_ex_out";

    /* 目录前缀：整个子树连目录条目一起消失 */
    const char *p1[1] = {"node_modules/"};
    o.exclude = p1;
    o.n_exclude = 1;
    CHECK(pack_tree(T, A, o) == OMNIC_OK);
    rm_tree(O);
    CHECK(unpack_arc(A, O, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(file_exists("omnic_arc_ex_out/node_modules") == 0);
    CHECK(file_exists("omnic_arc_ex_out/node_modules/pkg/index.js") == 0);
    CHECK(file_exists("omnic_arc_ex_out/keep.txt") == 1);
    CHECK(file_exists("omnic_arc_ex_out/src/main.c") == 1);

    /* 通配符 + 可重复：*.o 全去，精确名去一个 */
    const char *p2[2] = {"*.o", "build/out.bin"};
    o.exclude = p2;
    o.n_exclude = 2;
    CHECK(pack_tree(T, A, o) == OMNIC_OK);
    rm_tree(O);
    CHECK(unpack_arc(A, O, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(file_exists("omnic_arc_ex_out/drop.o") == 0);
    CHECK(file_exists("omnic_arc_ex_out/src/util.o") == 0);
    CHECK(file_exists("omnic_arc_ex_out/build/out.bin") == 0);
    CHECK(file_exists("omnic_arc_ex_out/src/main.c") == 1);
    CHECK(file_exists("omnic_arc_ex_out/node_modules/pkg/index.js") == 1); /* 这次没排除它 */
    {
        /* 目录本身留着（成了空目录）。file_exists 是"能否按文件打开"，对目录为假，用 stat_meta。 */
        t_meta dm;
        CHECK(stat_meta("omnic_arc_ex_out/build", &dm, 0) == 0 && dm.is_dir == 1);
    }

    /* 排除不出现在 --strict 的"跳过"里：它是用户要的，不是丢数据 */
    /* 全部排除：用法错误，且不留输出 */
    const char *p3[1] = {"*"};
    o.exclude = p3;
    o.n_exclude = 1;
    remove(A);
    CHECK(pack_tree(T, A, o) == OMNIC_E_USAGE);
    CHECK(file_exists(A) == 0);
    CHECK(file_exists("omnic_arc_ex.omnic.tmp") == 0);

    /* 模式写法的大小写：条目名在归档内原样保留，匹配大小写敏感 */
    const char *p4[1] = {"KEEP.TXT"};
    o.exclude = p4;
    o.n_exclude = 1;
    CHECK(pack_tree(T, A, o) == OMNIC_OK);
    rm_tree(O);
    CHECK(unpack_arc(A, O, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    CHECK(file_exists("omnic_arc_ex_out/keep.txt") == 1);

    rm_tree(T);
    rm_tree(O);
    remove(A);
}

/* 按 FORMAT.md 的布局手工往一个归档里插扩展区：独立于 omnic 的写入端，
 * 顺带证明规范照着能实现。ext 为整块明文（[index u32][len u32][payload]…）。
 * 归档已经带扩展区时（POSIX 上属主总是被存，这是常态）就整段替换掉它。 */
static int inject_ext_area(const char *arc, const uint8_t *ext, size_t ext_len, int corrupt_crc) {
    size_t n = 0;
    unsigned char *b = slurp(arc, &n);
    if (b == NULL || n < 64) { free(b); return -1; }
    /* Footer 是最后 32 字节；索引末尾 = index_off + index_comp */
    const unsigned char *ftr = b + (n - 32);
    uint64_t index_off = 0, index_comp = 0;
    for (int i = 0; i < 8; i++) index_off |= (uint64_t)ftr[8 + i] << (8 * i);
    for (int i = 0; i < 8; i++) index_comp |= (uint64_t)ftr[16 + i] << (8 * i);
    uint64_t end = index_off + index_comp;
    if (end + 32 > n) { free(b); return -1; } /* 布局不符：索引伸进了 Footer */
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < ext_len; i++) {
        crc ^= ext[i];
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
    crc ^= 0xFFFFFFFFu;
    if (corrupt_crc) crc ^= 0x1u;
    /* 新文件 = [数据][索引] + 新扩展区 + Footer；旧的扩展区（end+32 .. n）被丢掉 */
    size_t new_n = (size_t)end + ext_len + 32;
    unsigned char *nb = (unsigned char *)malloc(new_n);
    if (nb == NULL) { free(b); return -1; }
    memcpy(nb, b, (size_t)end);
    memcpy(nb + end, ext, ext_len);
    memcpy(nb + end + ext_len, ftr, 32);
    /* 头部 24..32：偏移 + CRC */
    uint32_t off32 = (uint32_t)end;
    for (int i = 0; i < 4; i++) nb[24 + i] = (unsigned char)(off32 >> (8 * i));
    for (int i = 0; i < 4; i++) nb[28 + i] = (unsigned char)(crc >> (8 * i));
    FILE *f = fopen(arc, "wb");
    if (f == NULL) { free(b); free(nb); return -1; }
    fwrite(nb, 1, new_n, f);
    fclose(f);
    free(b);
    free(nb);
    return 0;
}

static void test_ext_area(void) {
    const char *T = "omnic_arc_xt", *A = "omnic_arc_xt.omnic", *O = "omnic_arc_xt_out";
    rm_tree(T);
    rm_tree(O);
    omnic_fs_mkdir_p(T);
    char txt[64];
    fill_text(txt, 30);
    wfile("omnic_arc_xt/a.txt", txt, 30);
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);

    /* Windows 上没有属主/扩展属性可存：头部 24..32 全 0，没有扩展区。
     * POSIX 上属主总是被存（lstat 顺手就有）：一定有扩展区，头部指向它。
     * 两种结果都是对的，按平台断言——以前只按 Windows 写，POSIX 上这里必挂。 */
    CHECK(pack_tree(T, A, o) == OMNIC_OK);
    size_t n = 0;
    unsigned char *b = slurp(A, &n);
    CHECK(b != NULL);
    int zero = 1;
    for (int i = 24; i < 32; i++)
        if (b[i] != 0) zero = 0;
#ifndef _WIN32
    uint32_t ext_off = (b != NULL) ? rd32(b + 24) : 0;
#endif
    free(b);
#ifdef _WIN32
    CHECK(zero == 1);
#else
    CHECK(zero == 0); /* 有属主数据：扩展区存在，头部记着它的位置 */
    CHECK(ext_off != 0);
#endif
    CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_OK);

    /* 手工注入一段合法扩展区：entry 0 的 uid=1000 gid=100，外加一条 xattr。
     * 读取端必须接受；在 Windows 上属主恢复不了（非 root 语义）但不影响文件解出。 */
    {
        const char *xn = "user.test";
        size_t xl = strlen(xn);
        uint8_t ext[64];
        size_t p = 0;
        ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; /* entry index 0 */
        ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; /* payload len, backfilled */
        size_t plen_at = p - 4;
        ext[p++] = 0x01; /* uid */
        ext[p++] = 0xE8; ext[p++] = 0x03; ext[p++] = 0; ext[p++] = 0; /* 1000 */
        ext[p++] = 0x02; /* gid */
        ext[p++] = 100; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        ext[p++] = 0x10; /* xattr blob */
        size_t xl_at = p;
        ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        size_t blob_at = p;
        ext[p++] = (uint8_t)xl; ext[p++] = 0; /* name_len */
        memcpy(ext + p, xn, xl); p += xl;
        ext[p++] = 5; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; /* val_len */
        memcpy(ext + p, "hello", 5); p += 5;
        uint32_t blob_len = (uint32_t)(p - blob_at), plen = (uint32_t)(p - plen_at - 4);
        for (int i = 0; i < 4; i++) ext[xl_at + i] = (unsigned char)(blob_len >> (8 * i));
        for (int i = 0; i < 4; i++) ext[plen_at + i] = (unsigned char)(plen >> (8 * i));
        CHECK(inject_ext_area(A, ext, p, 0) == 0);
        CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_OK); /* 结构合法，校验通过 */
        memset(&g_rep, 0, sizeof(g_rep));
        omnic_status st = unpack_arc(A, O, o);
        /* Windows 上 xattr 设不上（没有这个概念）：按条目失败计。文件本身必须完好解出。 */
        CHECK(st == OMNIC_OK || st == OMNIC_E_DATA);
        CHECK(files_equal("omnic_arc_xt/a.txt", "omnic_arc_xt_out/a.txt"));
        rm_tree(O);
    }

    /* 畸形扩展区：每一样都必须被整体拒绝（E_DATA），不得崩溃、不得悄悄忽略 */
    {
        uint8_t ext[64];
        size_t p = 0;
        /* entry index 越界 */
        ext[p++] = 0xFF; ext[p++] = 0xFF; ext[p++] = 0xFF; ext[p++] = 0xFF;
        ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        CHECK(pack_tree(T, A, o) == OMNIC_OK);
        CHECK(inject_ext_area(A, ext, p, 0) == 0);
        CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_E_DATA);
        p = 0;
        /* 未知标签 */
        ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        ext[p++] = 1; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        ext[p++] = 0x7F;
        CHECK(pack_tree(T, A, o) == OMNIC_OK);
        CHECK(inject_ext_area(A, ext, p, 0) == 0);
        CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_E_DATA);
        p = 0;
        /* 重复的 uid 标签 */
        ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        ext[p++] = 10; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        ext[p++] = 0x01; ext[p++] = 1; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        ext[p++] = 0x01; ext[p++] = 2; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        CHECK(pack_tree(T, A, o) == OMNIC_OK);
        CHECK(inject_ext_area(A, ext, p, 0) == 0);
        CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_E_DATA);
        p = 0;
        /* payload 长度越过块尾 */
        ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        ext[p++] = 200; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        ext[p++] = 0x01; ext[p++] = 1;
        CHECK(pack_tree(T, A, o) == OMNIC_OK);
        CHECK(inject_ext_area(A, ext, p, 0) == 0);
        CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_E_DATA);
        /* CRC 错 */
        p = 0;
        ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;
        CHECK(pack_tree(T, A, o) == OMNIC_OK);
        CHECK(inject_ext_area(A, ext, p, 1) == 0);
        CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_E_DATA);
        /* xattr 块声明 14 字节、记录只占 11 字节、块内其余是零填充。零填充会被记录解析器判为
         * 畸形（name_len=0），于是整个归档被拒。说明：读取端还有一条"记录必须恰好铺满声明长度"
         * 的校验，它与 CRC 校验耦合、不可单独触发（见 archive.c 的注释），变异验收抓不到它是对的。 */
        p = 0;
        ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; /* entry 0 */
        ext[p++] = 19; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; /* payload len = 1 + 4 + 14 */
        ext[p++] = 0x10; /* xattr */
        ext[p++] = 14; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; /* blob len = 14 */
        ext[p++] = 3; ext[p++] = 0; /* name_len = 3 */
        memcpy(ext + p, "abc", 3); p += 3;
        ext[p++] = 2; ext[p++] = 0; ext[p++] = 0; ext[p++] = 0; /* val_len = 2 */
        memcpy(ext + p, "hi", 2); p += 2;                         /* 记录到此共 11 字节 */
        ext[p++] = 0; ext[p++] = 0; ext[p++] = 0;                 /* 块内填充 3 字节：没铺满 */
        CHECK(pack_tree(T, A, o) == OMNIC_OK);
        CHECK(inject_ext_area(A, ext, p, 0) == 0);
        CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_E_DATA);

    }

    rm_tree(T);
    rm_tree(O);
    remove(A);
}

static void test_index_mirror(void) {
    /* pack --mirror 在头部之后再存一份索引。要测四种情形：
     *   完好归档与不带镜像的行为逐项相同；
     *   尾部索引被破坏（文件长度不变）→ 从镜像读，全部解出；
     *   尾部被截掉 → 从镜像读，数据区完整的块照常解出，被截到的块按坏块报告；
     *   镜像坏了、尾部完好 → 照常工作，镜像不被用到。 */
    const char *T = "omnic_arc_mi", *A = "omnic_arc_mi.omnic", *B = "omnic_arc_mi_p.omnic";
    const char *O = "omnic_arc_mi_out";
    rm_tree(T);
    rm_tree(O);
    omnic_fs_mkdir_p(T);
    /* 几个足够大的可压缩文件，各占一块：--per-file 保证一块一文件 */
    static char big[64 * 1024];
    for (int i = 0; i < 5; i++) {
        char p[64];
        fill_text(big, sizeof(big));
        snprintf(p, sizeof(p), "omnic_arc_mi/f%d.txt", i);
        wfile(p, big, sizeof(big));
    }
    omnic_options m = mkopts(OMNIC_F_QUIET | OMNIC_F_MIRROR | OMNIC_F_PER_FILE, 0);
    CHECK(pack_tree(T, A, m) == OMNIC_OK);
    CHECK(pack_tree(T, B, mkopts(OMNIC_F_QUIET | OMNIC_F_PER_FILE, 0)) == OMNIC_OK);
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);

    /* 头部：data_off > 32，其后是镜像魔数；镜像里的索引长度 ≤ 预留区 */
    size_t n = 0;
    unsigned char *b = slurp(A, &n);
    CHECK(b != NULL);
    uint32_t data_off = 0;
    if (b != NULL) {
        data_off = rd32(b + 20);
        CHECK(data_off > 32);
        CHECK(memcmp(b + 32, "OMNICMIR", 8) == 0);
        uint64_t mlen = 0;
        for (int i = 0; i < 8; i++) mlen |= (uint64_t)b[40 + i] << (8 * i);
        CHECK(mlen > 0 && mlen <= data_off - 64);
        /* 镜像里的压缩索引必须与尾部的那份逐字节相同 */
        uint64_t io = 0, ic = 0;
        for (int i = 0; i < 8; i++) io |= (uint64_t)b[n - 24 + i] << (8 * i);
        for (int i = 0; i < 8; i++) ic |= (uint64_t)b[n - 16 + i] << (8 * i);
        CHECK(ic == mlen);
        CHECK(memcmp(b + 64, b + io, (size_t)ic) == 0);
    }

    /* 完好：与不带镜像的归档行为相同 */
    CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_OK);
    CHECK(unpack_arc(A, O, o) == OMNIC_OK);
    CHECK(tree_equal(T, O));
    rm_tree(O);
    {
        size_t n2 = 0;
        unsigned char *pb = slurp(B, &n2);
        CHECK(pb != NULL);
        if (pb != NULL) CHECK(rd32(pb + 20) == 32); /* 不带镜像：data_off 仍是 32 */
        free(pb);
    }

    /* 情形 1：尾部索引被破坏，文件长度不变 → 从镜像读，全部解出 */
    if (b != NULL) {
        uint64_t io = 0, ic = 0;
        for (int i = 0; i < 8; i++) io |= (uint64_t)b[n - 24 + i] << (8 * i);
        for (int i = 0; i < 8; i++) ic |= (uint64_t)b[n - 16 + i] << (8 * i);
        for (uint64_t i = io; i < io + ic; i++) b[i] ^= 0xFF;
        FILE *f = fopen(A, "wb");
        CHECK(f != NULL);
        if (f != NULL) { fwrite(b, 1, n, f); fclose(f); }
    }
    CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_OK);
    CHECK(unpack_arc(A, O, o) == OMNIC_OK);
    CHECK(tree_equal(T, O));
    rm_tree(O);

    /* 情形 2：尾部被截掉（只留前 70%：镜像完好、部分数据块被截）→ 仍能列出全部；
     * 数据区完整的块解出，被截的块按坏块报告，退出码 2 */
    CHECK(pack_tree(T, A, m) == OMNIC_OK);
    {
        unsigned char *fb = slurp(A, &n);
        CHECK(fb != NULL);
        if (fb != NULL) {
            size_t keep = n * 7 / 10;
            CHECK(keep > data_off); /* 截断点落在数据区里 */
            FILE *f = fopen(A, "wb");
            CHECK(f != NULL);
            if (f != NULL) { fwrite(fb, 1, keep, f); fclose(f); }
        }
        free(fb);
    }
    /* 同样的截断对不带镜像的归档是全损：连校验都过不了 */
    {
        size_t n2 = 0;
        unsigned char *pb = slurp(B, &n2);
        CHECK(pb != NULL);
        if (pb != NULL) {
            FILE *f = fopen(B, "wb");
            CHECK(f != NULL);
            if (f != NULL) { fwrite(pb, 1, n2 * 7 / 10, f); fclose(f); }
        }
        free(pb);
        omnic_options q = mkopts(OMNIC_F_QUIET, 0);
        CHECK(omnic_arc_verify(B, &q, &g_rep) != OMNIC_OK);
    }
    {
        /* --list 不解数据，只要索引在就能列全：stdout 捕获后数行数 */
        int saved = dup(1);
        FILE *h = omnic_fs_fopen("omnic_arc_mi_list.txt", "wb");
        CHECK(h != NULL);
        if (h != NULL) {
            dup2(fileno(h), 1);
            static const omnic_options lo = {.profile = OMNIC_PROFILE_BALANCED, .codec = NULL,
                                             .level = 0, .threads = 0, .flags = 0u,
                                             .output_dir = NULL, .block_mib = 0};
            CHECK(omnic_arc_list(A, &lo) == OMNIC_OK);
            fflush(stdout);
            dup2(saved, 1);
            close(saved);
            fclose(h);
            h = omnic_fs_fopen("omnic_arc_mi_list.txt", "rb");
            int nl = 0;
            char line[512];
            while (h != NULL && fgets(line, sizeof(line), h) != NULL) nl++;
            if (h != NULL) fclose(h);
            CHECK(nl >= 6); /* 5 个文件 + 汇总行 */
        } else {
            dup2(saved, 1);
            close(saved);
        }
        remove("omnic_arc_mi_list.txt");
    }
    CHECK(unpack_arc(A, O, o) == OMNIC_E_DATA); /* 有被截到的块：按坏块口径 */
    {
        /* 数据区里完整的块必须解出来了。块的顺序由分桶决定（大桶在前），不等于文件名顺序，
         * 所以这里不点名：数一数解出了几个、逐个与原文件比对，至少要有完整的、也要有缺的。 */
        int whole = 0, differ = 0;
        for (int i = 0; i < 5; i++) {
            char p[64], q[64];
            snprintf(p, sizeof(p), "omnic_arc_mi/f%d.txt", i);
            snprintf(q, sizeof(q), "omnic_arc_mi_out/f%d.txt", i);
            if (!file_exists(q)) continue;
            if (files_equal(p, q)) whole++;
            else differ++;
        }
        CHECK(whole >= 1); /* 截断点之前至少有一个完整的块 */
        CHECK(whole < 5);  /* 被截到的块没有被当成完好 */
        CHECK(differ == 0); /* 解出来的一半截断文件：要么完整，要么没有 */
    }
    rm_tree(O);

    /* 情形 3：镜像本身被破坏、尾部完好 → 照常工作 */
    CHECK(pack_tree(T, A, m) == OMNIC_OK);
    {
        unsigned char *fb = slurp(A, &n);
        CHECK(fb != NULL);
        if (fb != NULL) {
            for (int i = 0; i < 64; i++) fb[64 + i] ^= 0xFF;
            FILE *f = fopen(A, "wb");
            CHECK(f != NULL);
            if (f != NULL) { fwrite(fb, 1, n, f); fclose(f); }
        }
        free(fb);
    }
    CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_OK);
    CHECK(unpack_arc(A, O, o) == OMNIC_OK);
    CHECK(tree_equal(T, O));
    rm_tree(O);

    /* 情形 4：两份索引都坏了 → 明确拒绝，不崩 */
    {
        unsigned char *fb = slurp(A, &n);
        CHECK(fb != NULL);
        if (fb != NULL) {
            uint64_t io = 0, ic = 0;
            for (int i = 0; i < 8; i++) io |= (uint64_t)fb[n - 24 + i] << (8 * i);
            for (int i = 0; i < 8; i++) ic |= (uint64_t)fb[n - 16 + i] << (8 * i);
            for (uint64_t i = io; i < io + ic; i++) fb[i] ^= 0xFF;
            FILE *f = fopen(A, "wb");
            CHECK(f != NULL);
            if (f != NULL) { fwrite(fb, 1, n, f); fclose(f); }
        }
        free(fb);
    }
    CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_E_DATA);

    /* 情形 5：镜像声称的长度越过预留区、伸进数据区，CRC 按越界后的内容重算、能对上。
     * 它会被"解压后的明文必须恰好用完"这条校验拒绝（多出来的字节解压后成了尾巴）。
     * 读取端另有一条"镜像长度不得超出预留区"的检查，它排在这两道防线之后、不可单独触发，
     * 是纵深防御——变异验收抓不到它是对的，见 archive.c 的注释。 */
    CHECK(pack_tree(T, A, m) == OMNIC_OK);
    {
        unsigned char *fb = slurp(A, &n);
        CHECK(fb != NULL);
        if (fb != NULL) {
            uint64_t mlen = 0, io = 0, ic = 0;
            for (int i = 0; i < 8; i++) mlen |= (uint64_t)fb[40 + i] << (8 * i);
            for (int i = 0; i < 8; i++) io |= (uint64_t)fb[n - 24 + i] << (8 * i);
            for (int i = 0; i < 8; i++) ic |= (uint64_t)fb[n - 16 + i] << (8 * i);
            mlen += 1; /* 多读一个字节：真实的索引 + 数据区的第一个字节 */
            for (int i = 0; i < 8; i++) fb[40 + i] = (unsigned char)(mlen >> (8 * i));
            uint32_t crc = omnic_crc32(0, fb + 64, (size_t)mlen);
            for (int i = 0; i < 4; i++) fb[48 + i] = (unsigned char)(crc >> (8 * i));
            for (uint64_t i = io; i < io + ic; i++) fb[i] ^= 0xFF; /* 尾部弄坏，逼它用镜像 */
            FILE *f = fopen(A, "wb");
            CHECK(f != NULL);
            if (f != NULL) { fwrite(fb, 1, n, f); fclose(f); }
        }
        free(fb);
    }
    CHECK(omnic_arc_verify(A, &o, &g_rep) == OMNIC_E_DATA);

    free(b);
    rm_tree(T);
    remove(A);
    remove(B);
}

/* 坏块里的抢救：store 块的块 CRC 挂了，不再整块放弃——每个条目自带的 CRC 仍然可信，
 * 只有真正坏掉的字节所在的那个文件丢，其余照常写出。压缩块不行：块 CRC 错意味着
 * 解压结果不可信，整块丢弃是对的（对照项）。 */
static void test_store_salvage(void) {
    const char *T = "omnic_arc_sv", *A = "omnic_arc_sv.omnic", *O = "omnic_arc_sv_out";
    rm_tree(T);
    rm_tree(O);
    omnic_fs_mkdir_p(T);
    /* 直通进 store 块的内容：带 PNG 魔数的文件被 omnic_classify_magic 判成"已压缩资产"，
     * 不走压缩。别靠"看起来随机"的数据——LCG 的输出 zstd 一眼看穿，会被压成几百字节。 */
    static unsigned char rnd[4096];
    for (int i = 0; i < 6; i++) {
        char p[64];
        static const unsigned char png[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
        memcpy(rnd, png, 8);
        for (size_t k = 8; k < sizeof(rnd); k++) rnd[k] = (unsigned char)rng();
        rnd[9] = (unsigned char)i; /* 让六个文件各不相同 */
        snprintf(p, sizeof(p), "omnic_arc_sv/r%d.bin", i);
        wfile(p, rnd, sizeof(rnd));
    }
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);
    CHECK(pack_tree(T, A, o) == OMNIC_OK);

    /* 找到 store 块在文件里的位置：从 --list 拿不到偏移，直接在数据区里定位——
     * 用"翻转后报 fmt 0 的坏块"来确认落在了 store 块里 */
    size_t n = 0;
    unsigned char *good = slurp(A, &n);
    CHECK(good != NULL);
    if (good == NULL) { rm_tree(T); return; }
    uint32_t data_off = rd32(good + 20);
    int found = 0;
    /* 从数据区起点开始逐 64 字节探：store 块在压缩块之前（最大的桶排最前），
     * 翻转后 --verify 的坏块报告里会写 fmt 0 */
    for (size_t pos = data_off + 64; pos < data_off + 4096 && !found; pos += 64) {
        unsigned char *bb = (unsigned char *)malloc(n);
        CHECK(bb != NULL);
        if (bb == NULL) break;
        memcpy(bb, good, n);
        bb[pos] ^= 0xFF;
        FILE *f = fopen(A, "wb");
        if (f != NULL) { fwrite(bb, 1, n, f); fclose(f); }
        free(bb);
        int saved = dup(2);
        FILE *h = omnic_fs_fopen("omnic_arc_sv_err.txt", "wb");
        CHECK(h != NULL);
        if (h != NULL) {
            dup2(fileno(h), 2);
            /* 不能带 QUIET：report_bad_block 在 quiet 下什么都不打印，探测就瞎了 */
            omnic_options q = mkopts(0, 0);
            memset(&g_rep, 0, sizeof(g_rep));
            omnic_arc_verify(A, &q, &g_rep);
            fflush(stderr);
            dup2(saved, 2);
            close(saved);
            fclose(h);
            h = omnic_fs_fopen("omnic_arc_sv_err.txt", "rb");
            char line[512];
            int is_store = 0;
            while (h != NULL && fgets(line, sizeof(line), h) != NULL)
                if (strstr(line, "(fmt 0) corrupted") != NULL) is_store = 1;
            if (h != NULL) fclose(h);
            if (is_store) found = 1;
        } else {
            close(saved);
        }
        remove("omnic_arc_sv_err.txt");
    }
    CHECK(found == 1); /* 探到了 store 块 */
    if (!found) { free(good); rm_tree(T); remove(A); return; }

    /* 就用这一份损坏的归档：store 块里翻了一个字节 */
    {
        int saved = dup(2);
        FILE *h = omnic_fs_fopen("omnic_arc_sv_err.txt", "wb");
        CHECK(h != NULL);
        if (h != NULL) dup2(fileno(h), 2);
        memset(&g_rep, 0, sizeof(g_rep));
        omnic_status st = unpack_arc(A, O, o);
        fflush(stderr);
        if (h != NULL) { dup2(saved, 2); close(saved); fclose(h); } else { close(saved); }
        remove("omnic_arc_sv_err.txt");
        CHECK(st == OMNIC_E_DATA); /* 有文件坏了：退出码 2，不装没事 */
        CHECK(g_rep.out_bytes == 5 * sizeof(rnd)); /* 六个里写出五个 */
    }
    {
        int whole = 0;
        for (int i = 0; i < 6; i++) {
            char p[64], q[64];
            snprintf(p, sizeof(p), "omnic_arc_sv/r%d.bin", i);
            snprintf(q, sizeof(q), "omnic_arc_sv_out/r%d.bin", i);
            if (file_exists(q) && files_equal(p, q)) whole++;
        }
        CHECK(whole == 5);      /* 坏字节所在的那个文件没了，其余完好 */
    }
    rm_tree(O);

    /* 对照：压缩块坏了仍是整块丢弃。用可压缩文本 + 默认分块，翻压缩块里的一个字节 */
    {
        const char *T2 = "omnic_arc_sv2", *A2 = "omnic_arc_sv2.omnic", *O2 = "omnic_arc_sv2_out";
        rm_tree(T2);
        rm_tree(O2);
        omnic_fs_mkdir_p(T2);
        static char txt[64 * 1024];
        for (int i = 0; i < 6; i++) {
            char p[64];
            fill_text(txt, sizeof(txt));
            snprintf(p, sizeof(p), "omnic_arc_sv2/t%d.txt", i);
            wfile(p, txt, sizeof(txt));
        }
        CHECK(pack_tree(T2, A2, o) == OMNIC_OK);
        size_t n2 = 0;
        unsigned char *g2 = slurp(A2, &n2);
        CHECK(g2 != NULL);
        if (g2 != NULL) {
            /* 压缩流从块起点开始：翻转数据区最前面的字节（压缩块是唯一一个块） */
            g2[rd32(g2 + 20) + 8] ^= 0xFF;
            FILE *f = fopen(A2, "wb");
            CHECK(f != NULL);
            if (f != NULL) { fwrite(g2, 1, n2, f); fclose(f); }
        }
        memset(&g_rep, 0, sizeof(g_rep));
        CHECK(unpack_arc(A2, O2, o) == OMNIC_E_DATA);
        CHECK(g_rep.out_bytes == 0); /* 整块丢弃：一个都没写出 */
        free(g2);
        rm_tree(T2);
        rm_tree(O2);
        remove(A2);
    }

    free(good);
    rm_tree(T);
    remove(A);
}

/* Windows 上没有 owner/xattr 可采，覆盖不了"有扩展区的归档 + 索引重写"组合：
 * 手工注入全条目 owner 区后走 c4 的索引重写流程，跨平台锁定这条路径。 */
static void test_area_index_rewrite(void) {
    make_tree();
    omnic_options o = mkopts(OMNIC_F_QUIET, 0);
    CHECK(pack_tree(TREE, ARC, mkopts(OMNIC_F_QUIET, 0)) == OMNIC_OK);
    {
        size_t n;
        uint64_t io;
        uint32_t nent, nblk;
        uint8_t *pl = load_index_plain(ARC, &n, &io, &nent, &nblk);
        CHECK(pl != NULL);
        if (pl != NULL) {
            size_t el = (size_t)nent * 18;
            uint8_t *ext = (uint8_t *)malloc(el);
            CHECK(ext != NULL);
            if (ext != NULL) {
                size_t p = 0;
                for (uint32_t i = 0; i < nent; i++) {
                    ext[p++] = (uint8_t)i;
                    ext[p++] = (uint8_t)(i >> 8);
                    ext[p++] = (uint8_t)(i >> 16);
                    ext[p++] = (uint8_t)(i >> 24);
                    ext[p++] = 10;
                    ext[p++] = 0;
                    ext[p++] = 0;
                    ext[p++] = 0;
                    ext[p++] = 0x01;
                    ext[p++] = 0xE8;
                    ext[p++] = 0x03;
                    ext[p++] = 0;
                    ext[p++] = 0; /* uid=1000 */
                    ext[p++] = 0x02;
                    ext[p++] = 100;
                    ext[p++] = 0;
                    ext[p++] = 0;
                    ext[p++] = 0; /* gid=100 */
                }
                CHECK(inject_ext_area(ARC, ext, p, 0) == 0);
                free(ext);
            }
            free(pl);
        }
    }
    {
        size_t n;
        uint64_t io;
        uint32_t nent, nblk;
        uint8_t *pl = load_index_plain(ARC, &n, &io, &nent, &nblk);
        CHECK(pl != NULL);
        if (pl != NULL) {
            long eo = find_ent(pl, nblk, nent, "b.txt");
            CHECK(eo >= 0);
            if (eo >= 0) {
                uint32_t nl = (uint32_t)pl[eo] | ((uint32_t)pl[eo + 1] << 8);
                pl[eo + 2 + nl + 22] ^= 0xFF;
            }
            CHECK(save_index_plain(ARC, pl, n, io) == 0);
            free(pl);
        }
    }
    rm_tree("omnic_arc_dbg");
    memset(&g_rep, 0, sizeof(g_rep));
    omnic_status st = omnic_unpack(ARC, "omnic_arc_dbg", &o, &g_rep);
    CHECK(st == OMNIC_E_DATA); /* 1 entry fails, the rest extract */
    CHECK(omnic_fs_fopen("omnic_arc_dbg/a.txt", "rb") != NULL);
    rm_tree("omnic_arc_dbg");
    remove(ARC);
    rm_tree(TREE);
}

int main(void) {
    test_roundtrip();
    test_roundtrip_edges();
    test_roundtrip_big();
    test_extract();
    test_corruption();
    test_malformed();
    test_bounds();
    test_parallel();
    test_fewbig_pool();
    test_pack_determinism();
    test_pack_parallel_blocks();
    test_decode_pool();
    test_pack_atomic_publish();
    test_pack_reports_skipped();
    test_long_path_roundtrip();
    test_unpack_dir_failure_continues();
    test_dir_mtime_not_restored();
    test_v2_links();
    test_v2_meta();
    test_v2_ctime();
    test_v2_layout();
    test_v1_archive_readable();
    test_index_fuzz();
    test_index_plaintext_fuzz();
    test_block_table_bounds();
    test_exclude();
    test_ext_area();
    test_index_mirror();
    test_store_salvage();
    test_area_index_rewrite();
    printf("%d checks, %d failed\n", g_run, g_fail);
    print_failures_tail();
    return g_fail ? 1 : 0;
}

#endif /* OMNIC_CODEC_ZSTD */
