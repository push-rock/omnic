/* CLI 测试（tests/test_cli.c）
 *
 * 1. 参数解析：直接调 omnic_parse_args()。每个选项的长/短形式、取值范围、互斥、以及
 *    "选项用错命令"——用户最先撞到的一类错。
 * 2. 端到端：启动真正的 omnic.exe，核对退出码、stdout 的关键内容和落盘的产物。
 *
 * omnic.exe 的路径由 CMake 以 OMNIC_EXE 注入，不靠相对路径猜。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cli/argp.h"
#include "cli/report.h"
#include "core/archive.h"
#include "core/fs.h"
#include "core/util.h"
#include "omnic.h"

#if defined(_WIN32)
#include <io.h>
#include <process.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h> /* kill, SIGKILL */
#include <sys/wait.h>
#include <time.h>   /* nanosleep */
#include <unistd.h>
#endif

static int g_run = 0, g_fail = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        g_run++;                                                             \
        if (!(cond)) {                                                       \
            g_fail++;                                                        \
            printf("FAIL %s:%d: %s  [err: %s]\n", __FILE__, __LINE__, #cond, \
                   omnic_last_error());                                      \
        }                                                                    \
    } while (0)

/* ---- 小工具 ---- */
static int exists(const char *p) {
#if defined(_WIN32)
    return _access(p, 0) == 0;
#else
    return access(p, F_OK) == 0;
#endif
}
static void rm_rf(const char *d) {
    if (!exists(d)) return;
    char cmd[2048];
    snprintf(cmd, sizeof(cmd),
#if defined(_WIN32)
             "cmd /c rd /s /q \"%s\"",
#else
             "rm -rf \"%s\"",
#endif
             d);
    int rc = system(cmd);
    (void)rc;
}
static void wf(const char *p, const char *s) {
    FILE *f = fopen(p, "wb");
    if (f == NULL) return;
    fputs(s, f);
    fclose(f);
}
static char *slurp(const char *p, size_t *n) {
    FILE *f = fopen(p, "rb");
    if (f == NULL) return NULL;
    fseek(f, 0, SEEK_END);
    long s = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = (char *)malloc((size_t)s + 1);
    if (b == NULL) { fclose(f); return NULL; }
    *n = fread(b, 1, (size_t)s, f);
    b[*n] = '\0';
    fclose(f);
    return b;
}

/* ---- 参数解析：直接调。stderr 丢掉——解析函数返回 1 时已经把原因打过了 ---- */
static int parse(char **argv, int argc, omnic_args *a) {
#if defined(_WIN32)
    int saved = _dup(2);
    FILE *nul = fopen("NUL", "w");
    if (nul != NULL) _dup2(_fileno(nul), 2);
    int r = omnic_parse_args(argc, argv, a);
    fflush(stderr);
    if (nul != NULL) { _dup2(saved, 2); _close(saved); fclose(nul); }
    return r;
#else
    int saved = dup(2);
    int nul = open("/dev/null", O_WRONLY);
    if (nul >= 0) dup2(nul, 2);
    int r = omnic_parse_args(argc, argv, a);
    fflush(stderr);
    if (nul >= 0) { dup2(saved, 2); close(saved); close(nul); }
    return r;
#endif
}

/* 便捷宏：PARSE(&a, "omnic", "pack", "d") —— 数组以 NULL 结尾，argc 自动数 */
#define ARGV(...) ((char *[]){__VA_ARGS__, NULL})
#define ARGC(...) ((int)(sizeof((char *[]){__VA_ARGS__, NULL}) / sizeof(char *)) - 1)
#define PARSE(a, ...) parse(ARGV(__VA_ARGS__), ARGC(__VA_ARGS__), (a))

static void test_argp_commands(void) {
    omnic_args a;
    CHECK(PARSE(&a, "omnic", "c", "f") == 0 && strcmp(a.cmd, "c") == 0 && a.nfiles == 1);
    CHECK(PARSE(&a, "omnic", "compress", "f") == 0 && strcmp(a.cmd, "c") == 0);
    CHECK(PARSE(&a, "omnic", "d", "f") == 0 && strcmp(a.cmd, "d") == 0);
    CHECK(PARSE(&a, "omnic", "decompress", "f") == 0 && strcmp(a.cmd, "d") == 0);
    CHECK(PARSE(&a, "omnic", "analyze", "f") == 0 && strcmp(a.cmd, "analyze") == 0);
    CHECK(PARSE(&a, "omnic", "pack", "d") == 0 && strcmp(a.cmd, "pack") == 0);
    CHECK(PARSE(&a, "omnic", "unpack", "a") == 0 && strcmp(a.cmd, "unpack") == 0);
    CHECK(PARSE(&a, "omnic", "list") == 0 && strcmp(a.cmd, "list") == 0);
    CHECK(PARSE(&a, "omnic", "version") == 0 && strcmp(a.cmd, "version") == 0);
    CHECK(PARSE(&a, "omnic", "--version") == 0 && strcmp(a.cmd, "version") == 0);
    CHECK(PARSE(&a, "omnic", "-V") == 0 && strcmp(a.cmd, "version") == 0);
    CHECK(PARSE(&a, "omnic", "help") == 0 && strcmp(a.cmd, "help") == 0);
    CHECK(PARSE(&a, "omnic", "--help") == 0 && strcmp(a.cmd, "help") == 0);
    CHECK(PARSE(&a, "omnic", "-h") == 0 && strcmp(a.cmd, "help") == 0);
    { /* 没有参数 = help；未知命令 = 用法错误 */
        char *only[] = {"omnic", NULL};
        CHECK(parse(only, 1, &a) == 0 && strcmp(a.cmd, "help") == 0);
        CHECK(PARSE(&a, "omnic", "frobnicate") == 1);
    }
    /* 多个文件按序收集；选项和文件可以交错 */
    CHECK(PARSE(&a, "omnic", "c", "-k", "a", "-q", "b", "c") == 0 && a.nfiles == 3 &&
          strcmp(a.files[0], "a") == 0 && strcmp(a.files[2], "c") == 0);
    CHECK(PARSE(&a, "omnic", "c", "-k") == 1); /* 要文件的命令没给文件 */
    CHECK(PARSE(&a, "omnic", "pack") == 1);
    CHECK(PARSE(&a, "omnic", "unpack") == 1);
    CHECK(PARSE(&a, "omnic", "analyze") == 1);
    CHECK(PARSE(&a, "omnic", "d") == 1);
}

static void test_argp_switches(void) {
    omnic_args a;
    unsigned all = OMNIC_F_FORCE | OMNIC_F_KEEP | OMNIC_F_QUIET | OMNIC_F_EXPLAIN | OMNIC_F_PER_FILE |
                   OMNIC_F_NO_SKIP | OMNIC_F_STRICT | OMNIC_F_CTIME | OMNIC_F_XATTR | OMNIC_F_MIRROR |
                   OMNIC_F_LIST | OMNIC_F_VERIFY;
    /* 长形式 */
    CHECK(PARSE(&a, "omnic", "c", "--force", "--keep", "--quiet", "--explain", "f") == 0 &&
          (a.opts.flags & (OMNIC_F_FORCE | OMNIC_F_KEEP | OMNIC_F_QUIET | OMNIC_F_EXPLAIN)) ==
              (OMNIC_F_FORCE | OMNIC_F_KEEP | OMNIC_F_QUIET | OMNIC_F_EXPLAIN));
    CHECK(PARSE(&a, "omnic", "pack", "--per-file", "--no-skip", "--strict", "--ctime", "--xattr",
                "--mirror", "d") == 0 &&
          (a.opts.flags & (OMNIC_F_PER_FILE | OMNIC_F_NO_SKIP | OMNIC_F_STRICT | OMNIC_F_CTIME |
                           OMNIC_F_XATTR | OMNIC_F_MIRROR)) ==
              (OMNIC_F_PER_FILE | OMNIC_F_NO_SKIP | OMNIC_F_STRICT | OMNIC_F_CTIME | OMNIC_F_XATTR |
               OMNIC_F_MIRROR));
    CHECK(PARSE(&a, "omnic", "unpack", "--list", "a") == 0 && (a.opts.flags & OMNIC_F_LIST));
    CHECK(PARSE(&a, "omnic", "unpack", "--verify", "a") == 0 && (a.opts.flags & OMNIC_F_VERIFY));
    /* 短形式 */
    CHECK(PARSE(&a, "omnic", "c", "-f", "-k", "-q", "-x", "f") == 0 &&
          (a.opts.flags & (OMNIC_F_FORCE | OMNIC_F_KEEP | OMNIC_F_QUIET | OMNIC_F_EXPLAIN)) ==
              (OMNIC_F_FORCE | OMNIC_F_KEEP | OMNIC_F_QUIET | OMNIC_F_EXPLAIN));
    /* 默认：什么都没开，profile 是 balanced */
    CHECK(PARSE(&a, "omnic", "c", "f") == 0 && a.opts.flags == 0 &&
          a.opts.profile == OMNIC_PROFILE_BALANCED);
    /* 重复给同一个开关不出错 */
    CHECK(PARSE(&a, "omnic", "c", "-f", "--force", "f") == 0 && (a.opts.flags & OMNIC_F_FORCE));
    (void)all;
}

static void test_argp_values(void) {
    omnic_args a;
    /* profile：全名与缩写 */
    CHECK(PARSE(&a, "omnic", "c", "-p", "fast_compress", "f") == 0 && a.opts.profile == OMNIC_PROFILE_FAST_COMPRESS);
    CHECK(PARSE(&a, "omnic", "c", "-p", "fc", "f") == 0 && a.opts.profile == OMNIC_PROFILE_FAST_COMPRESS);
    CHECK(PARSE(&a, "omnic", "c", "--profile", "fast_decompress", "f") == 0 && a.opts.profile == OMNIC_PROFILE_FAST_DECOMPRESS);
    CHECK(PARSE(&a, "omnic", "c", "--profile", "fd", "f") == 0 && a.opts.profile == OMNIC_PROFILE_FAST_DECOMPRESS);
    CHECK(PARSE(&a, "omnic", "c", "-p", "best_ratio", "f") == 0 && a.opts.profile == OMNIC_PROFILE_BEST_RATIO);
    CHECK(PARSE(&a, "omnic", "c", "-p", "br", "f") == 0 && a.opts.profile == OMNIC_PROFILE_BEST_RATIO);
    CHECK(PARSE(&a, "omnic", "c", "-p", "balanced", "f") == 0 && a.opts.profile == OMNIC_PROFILE_BALANCED);
    CHECK(PARSE(&a, "omnic", "c", "-p", "bl", "f") == 0 && a.opts.profile == OMNIC_PROFILE_BALANCED);
    CHECK(PARSE(&a, "omnic", "c", "-p", "nonsense", "f") == 1);
    CHECK(PARSE(&a, "omnic", "c", "--profile", "NOSUCH", "f") == 1);
    /* codec / level / threads */
    CHECK(PARSE(&a, "omnic", "c", "-c", "zstd", "f") == 0 && a.opts.codec != NULL && strcmp(a.opts.codec, "zstd") == 0);
    CHECK(PARSE(&a, "omnic", "c", "--codec", "xz", "f") == 0 && strcmp(a.opts.codec, "xz") == 0);
    CHECK(PARSE(&a, "omnic", "c", "-l", "9", "f") == 0 && a.opts.level == 9);
    CHECK(PARSE(&a, "omnic", "c", "-l", "0", "f") == 0 && a.opts.level == 0); /* 0 是合法档位 */
    CHECK(PARSE(&a, "omnic", "c", "--level", "abc", "f") == 1);                /* 非数字 */
    CHECK(PARSE(&a, "omnic", "c", "--level", "x", "f") == 1);
    CHECK(PARSE(&a, "omnic", "c", "-T", "4", "f") == 0 && a.opts.threads == 4);
    CHECK(PARSE(&a, "omnic", "c", "--threads", "0", "f") == 0 && a.opts.threads == 0);
    CHECK(PARSE(&a, "omnic", "c", "--threads", "-1", "f") == 1);
    /* 输出位置：-o / --output-dir / -C / --dir 都落到 output_dir */
    CHECK(PARSE(&a, "omnic", "pack", "-o", "out.omnic", "d") == 0 && strcmp(a.opts.output_dir, "out.omnic") == 0);
    CHECK(PARSE(&a, "omnic", "pack", "--output-dir", "o.omnic", "d") == 0 && strcmp(a.opts.output_dir, "o.omnic") == 0);
    CHECK(PARSE(&a, "omnic", "unpack", "-C", "there", "a") == 0 && strcmp(a.opts.output_dir, "there") == 0);
    CHECK(PARSE(&a, "omnic", "unpack", "--dir", "here", "a") == 0 && strcmp(a.opts.output_dir, "here") == 0);
    /* block-size：1..1024 */
    CHECK(PARSE(&a, "omnic", "pack", "--block-size", "1", "d") == 0 && a.opts.block_mib == 1);
    CHECK(PARSE(&a, "omnic", "pack", "--block-size", "1024", "d") == 0 && a.opts.block_mib == 1024);
    CHECK(PARSE(&a, "omnic", "pack", "--block-size", "0", "d") == 1);
    CHECK(PARSE(&a, "omnic", "pack", "--block-size", "1025", "d") == 1);
    CHECK(PARSE(&a, "omnic", "pack", "--block-size", "big", "d") == 1);
    /* 不带值的选项：每个都要报错，不能把下一个当值吞掉 */
    CHECK(PARSE(&a, "omnic", "c", "-p") == 1);
    CHECK(PARSE(&a, "omnic", "c", "-c") == 1);
    CHECK(PARSE(&a, "omnic", "c", "-l") == 1);
    CHECK(PARSE(&a, "omnic", "c", "-T") == 1);
    CHECK(PARSE(&a, "omnic", "c", "-o") == 1);
    CHECK(PARSE(&a, "omnic", "c", "--profile") == 1);
    CHECK(PARSE(&a, "omnic", "pack", "--exclude") == 1);
    CHECK(PARSE(&a, "omnic", "unpack", "--file") == 1);
    CHECK(PARSE(&a, "omnic", "pack", "--block-size") == 1);
    /* 未知选项 */
    CHECK(PARSE(&a, "omnic", "c", "--frobnicate", "f") == 1);
    CHECK(PARSE(&a, "omnic", "c", "-Z", "f") == 1);
    CHECK(PARSE(&a, "omnic", "c", "-", "f") == 0 && a.nfiles == 2); /* 单个 "-" 是文件名，不是选项 */
}

static void test_argp_lists(void) {
    omnic_args a;
    /* 可重复的列表选项：--file、--exclude */
    CHECK(PARSE(&a, "omnic", "unpack", "--file", "a", "--file", "b/", "--file", "*.txt", "arc") == 0);
    CHECK(a.n_only == 3 && strcmp(a.only[0], "a") == 0 && strcmp(a.only[1], "b/") == 0 &&
          strcmp(a.only[2], "*.txt") == 0);
    CHECK(PARSE(&a, "omnic", "pack", "--exclude", "*.o", "--exclude", "node_modules/", "d") == 0);
    CHECK(a.n_exclude == 2 && strcmp(a.exclude[0], "*.o") == 0 && strcmp(a.exclude[1], "node_modules/") == 0);
    CHECK(a.opts.exclude == a.exclude && a.opts.n_exclude == 2); /* 交给 options 的指针和个数是对的 */
    /* 列表自动扩容：给 20 个 --file，超过初始的 8 */
    CHECK(PARSE(&a, "omnic", "unpack", "--file", "1", "--file", "2", "--file", "3", "--file", "4",
                "--file", "5", "--file", "6", "--file", "7", "--file", "8", "--file", "9",
                "--file", "10", "--file", "11", "--file", "12", "--file", "13", "--file", "14",
                "--file", "15", "--file", "16", "--file", "17", "--file", "18", "--file", "19",
                "--file", "20", "arc") == 0);
    CHECK(a.n_only == 20 && strcmp(a.only[19], "20") == 0);
    /* 文件列表也扩容：33 个文件 */
    {
        char *many[] = {"omnic", "c", "1", "2", "3", "4", "5", "6", "7", "8", "9", "10", "11", "12",
                        "13", "14", "15", "16", "17", "18", "19", "20", "21", "22", "23", "24", "25",
                        "26", "27", "28", "29", "30", "31", "32", "33", NULL};
        CHECK(parse(many, 35, &a) == 0 && a.nfiles == 33 && strcmp(a.files[32], "33") == 0);
    }
}

static void test_argp_command_scope(void) {
    omnic_args a;
    /* pack 专用的选项用在别的命令上：报错 */
    CHECK(PARSE(&a, "omnic", "unpack", "--strict", "a") == 1);
    CHECK(PARSE(&a, "omnic", "unpack", "--ctime", "a") == 1);
    CHECK(PARSE(&a, "omnic", "unpack", "--xattr", "a") == 1);
    CHECK(PARSE(&a, "omnic", "unpack", "--mirror", "a") == 1);
    CHECK(PARSE(&a, "omnic", "unpack", "--exclude", "x", "a") == 1);
    CHECK(PARSE(&a, "omnic", "c", "--mirror", "f") == 1);
    CHECK(PARSE(&a, "omnic", "analyze", "--strict", "f") == 1);
    /* unpack 专用的选项用在别的命令上：报错 */
    CHECK(PARSE(&a, "omnic", "pack", "--list", "d") == 1);
    CHECK(PARSE(&a, "omnic", "pack", "--verify", "d") == 1);
    CHECK(PARSE(&a, "omnic", "pack", "--file", "x", "d") == 1);
    CHECK(PARSE(&a, "omnic", "c", "--verify", "f") == 1);
    CHECK(PARSE(&a, "omnic", "analyze", "--list", "f") == 1);
    /* d 当 unpack 用时允许 --list/--verify/--file */
    CHECK(PARSE(&a, "omnic", "d", "--list", "a") == 0);
    CHECK(PARSE(&a, "omnic", "d", "--verify", "a") == 0);
    CHECK(PARSE(&a, "omnic", "d", "--file", "x", "a") == 0 && a.n_only == 1);
    /* --list 和 --file 互斥 */
    CHECK(PARSE(&a, "omnic", "unpack", "--list", "--file", "x", "a") == 1);
    /* pack 不接受 -c / -l：路由是逐文件的 */
    CHECK(PARSE(&a, "omnic", "pack", "-c", "zstd", "d") == 1);
    CHECK(PARSE(&a, "omnic", "pack", "-l", "9", "d") == 1);
    CHECK(PARSE(&a, "omnic", "pack", "--codec", "xz", "d") == 1);
    CHECK(PARSE(&a, "omnic", "pack", "--level", "5", "d") == 1);
    /* pack 接受它该接受的全部 */
    CHECK(PARSE(&a, "omnic", "pack", "-p", "br", "-T", "4", "--per-file", "--block-size", "8",
                "--strict", "dir") == 0 && a.opts.profile == OMNIC_PROFILE_BEST_RATIO &&
          a.opts.threads == 4 && a.opts.block_mib == 8);
}

/* ---- 端到端：跑真正的 omnic.exe ----
 * 子进程的 stdout+stderr 都进一个临时文件，跑完读回来。返回退出码：
 *   -1 = 启动失败；-2 = 超时被杀（每个子进程 60 s）。没有超时的话，omnic.exe 一旦死循环
 *   （变异验收时真发生过：codec 表越界不返回 NULL，list 命令的循环就停不下来），
 *   测试会永远挂着而不是变红。 */
#define OMNIC_E2E_TIMEOUT_MS 60000
static int run_omnic(char *const *argv, char **out) {
    char cap[128];
#if defined(_WIN32)
    snprintf(cap, sizeof(cap), "omnic_cli_%lu.txt", (unsigned long)GetCurrentProcessId());
#else
    snprintf(cap, sizeof(cap), "omnic_cli_%d.txt", (int)getpid());
#endif
    int rc;
#if defined(_WIN32)
    /* 把两个标准句柄都指到临时文件，再启动；子进程继承它们 */
    SECURITY_ATTRIBUTES sa = {sizeof(SECURITY_ATTRIBUTES), NULL, TRUE};
    HANDLE hf = CreateFileA(cap, GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf == INVALID_HANDLE_VALUE) { *out = NULL; return -1; }
    int saved_out = _dup(1), saved_err = _dup(2);
    fflush(stdout);
    fflush(stderr);
    _dup2(_open_osfhandle((intptr_t)hf, 0), 1);
    _dup2(_open_osfhandle((intptr_t)hf, 0), 2);
    intptr_t pid = _spawnv(_P_NOWAIT, OMNIC_EXE, (const char *const *)argv);
    fflush(stdout);
    fflush(stderr);
    _dup2(saved_out, 1);
    _dup2(saved_err, 2);
    _close(saved_out);
    _close(saved_err);
    CloseHandle(hf);
    if (pid < 0) { remove(cap); *out = NULL; return -1; }
    HANDLE hp = (HANDLE)pid; /* _spawnv 的返回值在 Windows 上就是进程句柄 */
    if (WaitForSingleObject(hp, OMNIC_E2E_TIMEOUT_MS) != WAIT_OBJECT_0) {
        TerminateProcess(hp, (UINT)-2);
        WaitForSingleObject(hp, 2000);
        CloseHandle(hp);
        remove(cap);
        *out = NULL; /* 调用方会 free(out)：不能留它未初始化 */
        return -2;
    }
    DWORD code = (DWORD)-1;
    GetExitCodeProcess(hp, &code);
    CloseHandle(hp);
    rc = (int)code;
#else
    pid_t pid = fork();
    if (pid < 0) { remove(cap); *out = NULL; return -1; }
    if (pid == 0) {
        int fd = open(cap, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(127);
        dup2(fd, 1);
        dup2(fd, 2);
        close(fd);
        execv(OMNIC_EXE, argv);
        _exit(127);
    }
    int st = 0;
    /* 轮询等待，到点就杀：不用 alarm，免得打搅同一进程里的其他计时 */
    int waited = 0;
    for (;;) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) break;
        if (r < 0) { rc = -1; break; }
        if (waited >= OMNIC_E2E_TIMEOUT_MS) {
            kill(pid, SIGKILL);
            waitpid(pid, &st, 0);
            remove(cap);
            *out = NULL;
            return -2;
        }
        struct timespec ts = {0, 20 * 1000 * 1000}; /* 20 ms */
        nanosleep(&ts, NULL);
        waited += 20;
    }
    rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
#endif
    size_t n = 0;
    *out = slurp(cap, &n);
    remove(cap);
    return rc;
}

/* argv[0] 是程序名，和真实的 main() 收到的一致 */
#define RUN(out, ...) ((char *[]){(char *)OMNIC_EXE, __VA_ARGS__, NULL})
#define RC_OK 0
#define RC_USAGE 1

static void test_e2e_help_version_list(void) {
    char *out = NULL;
    int rc;
    /* help：退出码 0，列出每条命令和每个选项（新加的选项漏了帮助，是真实发生过的事） */
    rc = run_omnic(RUN(out, "help"), &out);
    CHECK(rc == RC_OK);
    CHECK(out != NULL && strstr(out, "omnic pack") != NULL);
    CHECK(out != NULL && strstr(out, "omnic unpack") != NULL);
    CHECK(out != NULL && strstr(out, "omnic analyze") != NULL);
    CHECK(out != NULL && strstr(out, "--exclude") != NULL);
    CHECK(out != NULL && strstr(out, "--mirror") != NULL);
    CHECK(out != NULL && strstr(out, "--xattr") != NULL);
    CHECK(out != NULL && strstr(out, "--strict") != NULL);
    CHECK(out != NULL && strstr(out, "--file") != NULL);
    CHECK(out != NULL && strstr(out, "--block-size") != NULL);
    free(out);
    /* --help / -h / 不带参数：都是 help */
    CHECK(run_omnic(RUN(out, "--help"), &out) == RC_OK && out != NULL && strstr(out, "usage:") != NULL);
    free(out);
    CHECK(run_omnic(RUN(out, "-h"), &out) == RC_OK && out != NULL && strstr(out, "usage:") != NULL);
    free(out);
    /* 不带参数：也是 help（RUN 宏至少要一个参数，这里手写 argv） */
    { char *bare[] = {(char *)OMNIC_EXE, NULL}; CHECK(run_omnic(bare, &out) == RC_OK && out != NULL && strstr(out, "usage:") != NULL); }
    free(out);
    /* version：带版本号 */
    rc = run_omnic(RUN(out, "version"), &out);
    CHECK(rc == RC_OK);
    CHECK(out != NULL && strstr(out, omnic_version_str()) != NULL);
    free(out);
    CHECK(run_omnic(RUN(out, "--version"), &out) == RC_OK && out != NULL && strstr(out, "omnic ") != NULL);
    free(out);
    /* list：每个能压缩的 codec 和能解压的格式都在 */
    rc = run_omnic(RUN(out, "list"), &out);
    CHECK(rc == RC_OK);
    CHECK(out != NULL && strstr(out, "zstd") != NULL);
    CHECK(out != NULL && strstr(out, "xz") != NULL);
    CHECK(out != NULL && strstr(out, "brotli") != NULL);
    CHECK(out != NULL && strstr(out, "decode-only") != NULL);
    CHECK(out != NULL && strstr(out, "bzip2") != NULL); /* 只能解的也在 */
    free(out);
    /* 用法错误：退出码 1，stderr 有原因 */
    CHECK(run_omnic(RUN(out, "frobnicate"), &out) == RC_USAGE && out != NULL && strstr(out, "unknown command") != NULL);
    free(out);
    CHECK(run_omnic(RUN(out, "pack"), &out) == RC_USAGE && out != NULL && strstr(out, "requires at least one file") != NULL);
    free(out);
    CHECK(run_omnic(RUN(out, "unpack", "--mirror", "x.omnic"), &out) == RC_USAGE && out != NULL && strstr(out, "only apply to pack") != NULL);
    free(out);
    CHECK(run_omnic(RUN(out, "c", "--bogus", "f"), &out) == RC_USAGE && out != NULL && strstr(out, "unknown option") != NULL);
    free(out);
    CHECK(run_omnic(RUN(out, "pack", "--block-size", "9999", "d"), &out) == RC_USAGE && out != NULL && strstr(out, "1..1024") != NULL);
    free(out);
}

/* 真实的压缩/解压/打包/解包：每条命令跑一遍，核对退出码、输出和落盘的产物 */
static void test_e2e_workflows(void) {
    char *out = NULL;
    int rc;
    /* 一段能被压缩的文本 */
    wf("omnic_cli_src.txt",
       "the quick brown fox jumps over the lazy dog. the quick brown fox jumps over the lazy dog.\n"
       "the quick brown fox jumps over the lazy dog. the quick brown fox jumps over the lazy dog.\n"
       "the quick brown fox jumps over the lazy dog. the quick brown fox jumps over the lazy dog.\n");
    rm_rf("omnic_cli_src.txt.zst");
    rm_rf("omnic_cli_src.txt.xz");

    /* c：压缩后源文件默认被删（和 gzip 一样），产物存在；-k 保留源文件 */
    rc = run_omnic(RUN(out, "c", "-k", "-c", "zstd", "-q", "omnic_cli_src.txt"), &out);
    CHECK(rc == RC_OK);
    CHECK(exists("omnic_cli_src.txt.zst"));
    CHECK(exists("omnic_cli_src.txt"));
    free(out);
    /* 输出已经在：不覆盖，报错并提示 --force（和 gzip 一样，不悄悄吃掉已有的东西） */
    rc = run_omnic(RUN(out, "c", "-k", "-c", "zstd", "-q", "omnic_cli_src.txt"), &out);
    CHECK(rc == RC_USAGE && out != NULL && strstr(out, "already exists") != NULL && strstr(out, "--force") != NULL);
    CHECK(exists("omnic_cli_src.txt")); /* 源文件没被删 */
    free(out);
    remove("omnic_cli_src.txt.zst");
    /* 没有 -k：成功后源文件被删 */
    rc = run_omnic(RUN(out, "c", "-c", "zstd", "-q", "omnic_cli_src.txt"), &out);
    CHECK(rc == RC_OK);
    CHECK(!exists("omnic_cli_src.txt"));
    free(out);
    remove("omnic_cli_src.txt.zst");
    /* 不带 -q 时打印报告：有 codec 名和压缩比 */
    wf("omnic_cli_src.txt", "hello hello hello hello hello hello\n");
    rc = run_omnic(RUN(out, "c", "-k", "-c", "zstd", "omnic_cli_src.txt"), &out);
    CHECK(rc == RC_OK);
    CHECK(out != NULL && strstr(out, "zstd") != NULL);
    CHECK(out != NULL && strstr(out, "bytes") != NULL);
    CHECK(out != NULL && strstr(out, "balanced") != NULL);
    free(out);
    remove("omnic_cli_src.txt.zst");
    /* -x 解释决策 */
    rc = run_omnic(RUN(out, "c", "-k", "-c", "zstd", "-x", "omnic_cli_src.txt"), &out);
    CHECK(rc == RC_OK && out != NULL && strstr(out, "omnic_cli_src.txt") != NULL);
    free(out);
    /* 显式指定 codec 名是错的 */
    CHECK(run_omnic(RUN(out, "c", "-c", "nosuchcodec", "omnic_cli_src.txt"), &out) != RC_OK);
    free(out);

    /* d：按魔数自动识别格式，解回原文 */
    remove("omnic_cli_src.txt");
    rc = run_omnic(RUN(out, "d", "-k", "-q", "omnic_cli_src.txt.zst"), &out);
    CHECK(rc == RC_OK);
    {
        size_t n = 0;
        char *b = slurp("omnic_cli_src.txt", &n);
        CHECK(b != NULL && n > 0 && strstr(b, "hello hello") != NULL);
        free(b);
    }
    free(out);
    /* 换一种 codec 再来一遍，证明是按内容识别而不是按扩展名 */
    rc = run_omnic(RUN(out, "c", "-k", "-c", "xz", "-q", "omnic_cli_src.txt"), &out);
    CHECK(rc == RC_OK && exists("omnic_cli_src.txt.xz"));
    free(out);
    remove("omnic_cli_src.txt");
    rc = run_omnic(RUN(out, "d", "-k", "-q", "omnic_cli_src.txt.xz"), &out);
    CHECK(rc == RC_OK && exists("omnic_cli_src.txt"));
    free(out);
    /* 解一个不存在的文件 */
    CHECK(run_omnic(RUN(out, "d", "omnic_cli_nope.zst"), &out) != RC_OK);
    free(out);

    /* analyze：不压缩，只报告 */
    rc = run_omnic(RUN(out, "analyze", "omnic_cli_src.txt"), &out);
    CHECK(rc == RC_OK);
    CHECK(out != NULL && strstr(out, "entropy") != NULL);
    CHECK(out != NULL && strstr(out, "omnic_cli_src.txt") != NULL);
    free(out);
    /* analyze 一个目录：明确的用法错误，不是底层的 permission denied */
    omnic_fs_mkdir_p("omnic_cli_dir");
    rc = run_omnic(RUN(out, "analyze", "omnic_cli_dir"), &out);
    CHECK(rc == RC_USAGE);
    CHECK(out != NULL && strstr(out, "is a directory") != NULL);
    free(out);

    /* pack / unpack：一棵小树 */
    rm_rf("omnic_cli_dir");
    omnic_fs_mkdir_p("omnic_cli_dir/sub");
    wf("omnic_cli_dir/a.txt", "alpha alpha alpha alpha alpha alpha alpha alpha\n");
    wf("omnic_cli_dir/sub/b.txt", "beta beta beta beta beta beta beta beta\n");
    remove("omnic_cli_dir.omnic");
    rc = run_omnic(RUN(out, "pack", "-q", "omnic_cli_dir"), &out);
    CHECK(rc == RC_OK);
    CHECK(exists("omnic_cli_dir.omnic"));
    free(out);
    /* 默认归档名就是 <dir>.omnic；用 -o 另指 */
    remove("omnic_cli_dir.omnic");
    rc = run_omnic(RUN(out, "pack", "-q", "-o", "omnic_cli_custom.omnic", "omnic_cli_dir"), &out);
    CHECK(rc == RC_OK && exists("omnic_cli_custom.omnic"));
    remove("omnic_cli_custom.omnic");
    free(out);
    /* 不带 -q：打印分类和块的摘要 */
    rc = run_omnic(RUN(out, "pack", "omnic_cli_dir"), &out);
    CHECK(rc == RC_OK && out != NULL && strstr(out, "classified") != NULL);
    free(out);
    /* pack 的源目录不存在 */
    CHECK(run_omnic(RUN(out, "pack", "omnic_cli_nodir"), &out) != RC_OK);
    free(out);

    /* --list / --verify */
    rc = run_omnic(RUN(out, "unpack", "--list", "omnic_cli_dir.omnic"), &out);
    CHECK(rc == RC_OK);
    CHECK(out != NULL && strstr(out, "a.txt") != NULL);
    CHECK(out != NULL && strstr(out, "sub/b.txt") != NULL);
    CHECK(out != NULL && strstr(out, "dir") != NULL);
    free(out);
    rc = run_omnic(RUN(out, "unpack", "--verify", "omnic_cli_dir.omnic"), &out);
    CHECK(rc == RC_OK && out != NULL && strstr(out, "verified") != NULL);
    free(out);
    /* 解包：默认到 <archive>_out；-C 另指 */
    rm_rf("omnic_cli_dir.omnic_out");
    rc = run_omnic(RUN(out, "unpack", "-q", "omnic_cli_dir.omnic"), &out);
    CHECK(rc == RC_OK && exists("omnic_cli_dir.omnic_out/a.txt") && exists("omnic_cli_dir.omnic_out/sub/b.txt"));
    free(out);
    rm_rf("omnic_cli_dir.omnic_out");
    rc = run_omnic(RUN(out, "unpack", "-q", "-C", "omnic_cli_here", "omnic_cli_dir.omnic"), &out);
    CHECK(rc == RC_OK && exists("omnic_cli_here/a.txt"));
    free(out);
    /* 不带 -q：打印解出多少字节 */
    rc = run_omnic(RUN(out, "unpack", "-C", "omnic_cli_here", "-f", "omnic_cli_dir.omnic"), &out);
    CHECK(rc == RC_OK && out != NULL && strstr(out, "extracted") != NULL);
    free(out);
    /* 整树解包到已有文件上：默认就是覆盖，不需要 -f（FORMAT.md 的 Unpacker behavior 写明的行为；
     * 只有 --file 单选时才要求 -f——见下面的 --file 用例）。zip/7z 会问，omnic 不问。 */
    rc = run_omnic(RUN(out, "unpack", "-q", "-C", "omnic_cli_here", "omnic_cli_dir.omnic"), &out);
    CHECK(rc == RC_OK && exists("omnic_cli_here/a.txt"));
    free(out);
    /* --file 单选解到已有文件上：这个要 -f，否则报错并提示 */
    rm_rf("omnic_cli_one");
    rc = run_omnic(RUN(out, "unpack", "-q", "-C", "omnic_cli_one", "--file", "a.txt", "omnic_cli_dir.omnic"), &out);
    CHECK(rc == RC_OK && exists("omnic_cli_one/a.txt") && !exists("omnic_cli_one/sub/b.txt"));
    free(out);
    rc = run_omnic(RUN(out, "unpack", "-q", "-C", "omnic_cli_one", "--file", "a.txt", "omnic_cli_dir.omnic"), &out);
    CHECK(rc != RC_OK && out != NULL && strstr(out, "-f") != NULL);
    free(out);
    rc = run_omnic(RUN(out, "unpack", "-q", "-f", "-C", "omnic_cli_one", "--file", "a.txt", "omnic_cli_dir.omnic"), &out);
    CHECK(rc == RC_OK);
    free(out);
    /* d 也能解归档：自动按魔数分流 */
    rm_rf("omnic_cli_dir.omnic_out");
    rc = run_omnic(RUN(out, "d", "-q", "omnic_cli_dir.omnic"), &out);
    CHECK(rc == RC_OK && exists("omnic_cli_dir.omnic_out/a.txt"));
    free(out);
    /* 坏归档：数据错误退出码 2 */
    {
        FILE *f = fopen("omnic_cli_bad.omnic", "wb");
        fputs("OMNICARC garbage garbage garbage", f);
        fclose(f);
    }
    CHECK(run_omnic(RUN(out, "unpack", "-q", "omnic_cli_bad.omnic"), &out) == 2);
    free(out);
    /* 多个文件一次处理：c 两个、d 两个。-k 压缩后源文件还在，所以 d 会撞上"输出已存在"：
     * omnic 正确地拒绝覆盖（两个都报），这里先把它写成断言，再删掉源文件重解 */
    wf("omnic_cli_m1.txt", "one one one one one one one\n");
    wf("omnic_cli_m2.txt", "two two two two two two two\n");
    rc = run_omnic(RUN(out, "c", "-k", "-q", "omnic_cli_m1.txt", "omnic_cli_m2.txt"), &out);
    CHECK(rc == RC_OK && exists("omnic_cli_m1.txt.zst") && exists("omnic_cli_m2.txt.zst"));
    free(out);
    rc = run_omnic(RUN(out, "d", "-k", "-q", "omnic_cli_m1.txt.zst", "omnic_cli_m2.txt.zst"), &out);
    CHECK(rc == RC_USAGE && out != NULL && strstr(out, "already exists") != NULL);
    free(out);
    remove("omnic_cli_m1.txt");
    remove("omnic_cli_m2.txt");
    rc = run_omnic(RUN(out, "d", "-k", "-q", "omnic_cli_m1.txt.zst", "omnic_cli_m2.txt.zst"), &out);
    CHECK(rc == RC_OK && exists("omnic_cli_m1.txt") && exists("omnic_cli_m2.txt"));
    free(out);
    /* 其中一个失败：退出码非零，另一个照常处理 */
    remove("omnic_cli_m1.txt");
    rc = run_omnic(RUN(out, "d", "-q", "omnic_cli_nope.zst", "omnic_cli_m1.txt.zst"), &out);
    CHECK(rc != RC_OK && exists("omnic_cli_m1.txt")); /* 不存在的那个报错，好的那个仍然解出来了 */
    free(out);

    /* 打包选项真的生效：--exclude 让条目消失 */
    remove("omnic_cli_dir.omnic");
    rc = run_omnic(RUN(out, "pack", "-q", "--exclude", "*.txt", "--per-file", "--mirror", "--ctime", "omnic_cli_dir"), &out);
    CHECK(rc == RC_OK && exists("omnic_cli_dir.omnic"));
    rc = run_omnic(RUN(out, "unpack", "--list", "omnic_cli_dir.omnic"), &out);
    CHECK(rc == RC_OK && out != NULL && strstr(out, "a.txt") == NULL);
    free(out);
    /* --strict 在这棵干净的树上不报错 */
    rc = run_omnic(RUN(out, "pack", "-q", "--strict", "omnic_cli_dir"), &out);
    CHECK(rc == RC_OK);
    free(out);

    /* 收尾 */
    rm_rf("omnic_cli_dir"); rm_rf("omnic_cli_dir.omnic_out"); rm_rf("omnic_cli_here"); rm_rf("omnic_cli_one");
    remove("omnic_cli_dir.omnic"); remove("omnic_cli_bad.omnic");
    remove("omnic_cli_src.txt"); remove("omnic_cli_src.txt.zst"); remove("omnic_cli_src.txt.xz");
    remove("omnic_cli_m1.txt"); remove("omnic_cli_m2.txt"); remove("omnic_cli_m1.txt.zst"); remove("omnic_cli_m2.txt.zst");
}

int main(void) {
    test_argp_commands();
    test_argp_switches();
    test_argp_values();
    test_argp_lists();
    test_argp_command_scope();
    test_e2e_help_version_list();
    test_e2e_workflows();
    printf("%d checks, %d failed\n", g_run, g_fail);
    return g_fail ? 1 : 0;
}
