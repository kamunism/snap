/* snap — минималистичная система контроля версий на чистом C.
 * Версия 0.4.0 - final?
 *
 * Команды:
 *   snap init                    - создать хранилище .snap/
 *   snap save "описание"         - сохранить снимок проекта
 *   snap log                     - показать историю снимков
 *   snap status                  - что изменилось с последнего снимка
 *   snap restore <N|имя|latest>  - откатить проект (удаляет лишние файлы)
 *   snap switch  <N|имя|latest>  - переключить файлы на снимок (лишние НЕ трогает)
 *   snap rm <шаблон>...          - удалить файлы из рабочей копии
 *   snap show <N> <file>         - показать файл из снимка
 *   snap ls <N>                  - список файлов в снимке
 *   snap diff <N>                - сравнить рабочую копию с версией N
 *   snap head                    - показать текущую версию
 *   snap gc                      - удалить неиспользуемые объекты
 *   snap verify                  - проверить целостность объектов
 *   snap --version               - показать версию
 *
 * Сборка:
 *   clang -O2 -Wall snap.c -o snap
 */

#define _POSIX_C_SOURCE 200809L

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>
#include <fnmatch.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>

#define VERSION        "0.4.0 - final?"
#define FORMAT_VERSION 1
#define SNAP_DIR       ".snap"
#define OBJ_DIR        ".snap/objects"
#define COM_DIR        ".snap/commits"
#define HEAD_FILE      ".snap/HEAD"
#define LOCK_FILE      ".snap/lock"
#define PATH_BUF       2048
#define MAX_IGNORE     128

/* ------------------------------------------------------------------ */
/* Цветной вывод                                                       */
/* ------------------------------------------------------------------ */

static int use_color = 0;

static void setup_color(void) { use_color = isatty(STDOUT_FILENO); }

#define C_RED    (use_color ? "\033[31m" : "")
#define C_GREEN  (use_color ? "\033[32m" : "")
#define C_YELLOW (use_color ? "\033[33m" : "")
#define C_CYAN   (use_color ? "\033[36m" : "")
#define C_RESET  (use_color ? "\033[0m" : "")

/* ------------------------------------------------------------------ */
/* Хэширование и копирование                                          */
/* ------------------------------------------------------------------ */

uint64_t hash_file(const char *filepath, size_t *out_size)
{
    FILE *f;
    uint64_t hash;
    unsigned char buf[8192];
    size_t n, total;

    f = fopen(filepath, "rb");
    if (!f) return 0;

    hash = 14695981039346656037ULL;
    total = 0;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
        total += n;
        for (size_t i = 0; i < n; i++) {
            hash ^= buf[i];
            hash *= 1099511628211ULL;
        }
    }
    fclose(f);
    if (out_size) *out_size = total;
    return hash;
}

int copy_file(const char *src, const char *dst)
{
    FILE *in, *out;
    char buf[8192];
    size_t n;

    in = fopen(src, "rb");
    if (!in) return -1;
    out = fopen(dst, "wb");
    if (!out) { fclose(in); return -1; }

    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(in); fclose(out); return -1;
        }
    }
    fclose(in);
    fclose(out);
    return 0;
}

/* ------------------------------------------------------------------ */
/* HEAD (атомарная запись через .tmp + rename)                        */
/* ------------------------------------------------------------------ */

int get_head(void)
{
    FILE *f;
    int ver;

    f = fopen(HEAD_FILE, "r");
    if (!f) return 0;
    ver = 0;
    if (fscanf(f, "%d", &ver) != 1) ver = 0;
    fclose(f);
    return ver;
}

void set_head(int ver)
{
    char tmp[PATH_BUF];
    FILE *f;

    snprintf(tmp, sizeof tmp, "%s.tmp", HEAD_FILE);
    f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "%d\n", ver);
    fclose(f);
    rename(tmp, HEAD_FILE);
}

/* ------------------------------------------------------------------ */
/* Lock (защита от параллельных запусков save/gc)                     */
/* ------------------------------------------------------------------ */

static int lock_fd = -1;

static int acquire_lock(void)
{
    char buf[32];
    int n, attempt;

    for (attempt = 0; attempt < 2; attempt++) {
        lock_fd = open(LOCK_FILE, O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (lock_fd >= 0) {
            n = snprintf(buf, sizeof buf, "%d\n", (int)getpid());
            if (write(lock_fd, buf, n) < 0) { /* ignore */ }
            return 0;
        }

        /* Файл уже есть. Проверим, жив ли держатель. */
        FILE *f = fopen(LOCK_FILE, "r");
        if (!f) return -1;
        int pid = 0;
        if (fscanf(f, "%d", &pid) != 1) pid = 0;
        fclose(f);

        if (pid > 0 && kill(pid, 0) == 0)
            return -1;  /* реально занято живым процессом */

        /* Держатель мёртв — снимаем залипший lock и пробуем снова. */
        unlink(LOCK_FILE);
    }
    return -1;
}

static void release_lock(void)
{
    if (lock_fd >= 0) {
        close(lock_fd);
        unlink(LOCK_FILE);
        lock_fd = -1;
    }
}

/* ------------------------------------------------------------------ */
/* Фильтр служебных файлов                                            */
/* ------------------------------------------------------------------ */

static int should_skip(const char *relchild, const char *dname,
                       const char *rel, const struct stat *st)
{
    if (*rel != '\0') return 0;
    if (!strcmp(relchild, ".snap")) return 1;
    if (!strcmp(relchild, ".snapignore")) return 1;
    if (S_ISREG(st->st_mode) &&
        (!strcmp(dname, "snap") || !strcmp(dname, "snap.exe"))) return 1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* .snapignore                                                        */
/* ------------------------------------------------------------------ */

static char ignore_pat[MAX_IGNORE][512];
static int  ignore_cnt = -1;

static void ignore_load(void)
{
    FILE *f;
    char buf[512];
    int len;

    if (ignore_cnt >= 0) return;
    ignore_cnt = 0;
    f = fopen(".snapignore", "r");
    if (!f) return;

    while (fgets(buf, sizeof(buf), f) != NULL && ignore_cnt < MAX_IGNORE) {
        buf[strcspn(buf, "\r\n")] = 0;
        if (buf[0] == 0 || buf[0] == '#') continue;
        strncpy(ignore_pat[ignore_cnt], buf, 511);
        ignore_pat[ignore_cnt][511] = 0;
        len = (int)strlen(ignore_pat[ignore_cnt]);
        if (len > 0 && ignore_pat[ignore_cnt][len - 1] == '/')
            ignore_pat[ignore_cnt][len - 1] = 0;
        ignore_cnt++;
    }
    fclose(f);
}

static int is_ignored(const char *path)
{
    const char *base;
    int i;

    if (ignore_cnt < 0) ignore_load();
    base = strrchr(path, '/');
    base = base ? base + 1 : path;

    for (i = 0; i < ignore_cnt; i++) {
        if (fnmatch(ignore_pat[i], path, FNM_PATHNAME) == 0) return 1;
        if (fnmatch(ignore_pat[i], base, 0) == 0) return 1;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Безопасность путей                                                 */
/* ------------------------------------------------------------------ */

static int is_safe_relpath(const char *p)
{
    const char *c;
    if (!p || !*p) return 0;
    if (p[0] == '/') return 0;

    c = p;
    while (*c) {
        const char *seg_end = c;
        size_t len;
        while (*seg_end && *seg_end != '/') seg_end++;
        len = (size_t)(seg_end - c);
        if (len == 2 && c[0] == '.' && c[1] == '.') return 0;
        if (*seg_end == '/') c = seg_end + 1;
        else break;
    }
    return 1;
}

static void make_parent_dirs(const char *path)
{
    char buf[PATH_BUF];
    char *p;

    strncpy(buf, path, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(buf, 0755);
            *p = '/';
        }
    }
}

/* ------------------------------------------------------------------ */
/* Список путей (с сортировкой и bsearch)                              */
/* ------------------------------------------------------------------ */

struct path_list {
    char **items;
    size_t n, cap;
};

static void pl_add(struct path_list *pl, const char *s)
{
    if (pl->n == pl->cap) {
        pl->cap = pl->cap ? pl->cap * 2 : 64;
        pl->items = realloc(pl->items, pl->cap * sizeof(char *));
    }
    pl->items[pl->n++] = strdup(s);
}

static int cmp_str_ptr(const void *a, const void *b)
{
    return strcmp(*(const char **)a, *(const char **)b);
}

static void pl_sort(struct path_list *pl)
{
    if (pl->n > 1)
        qsort(pl->items, pl->n, sizeof(char *), cmp_str_ptr);
}

static int pl_contains(struct path_list *pl, const char *s)
{
    char *key = (char *)s;
    if (pl->n == 0) return 0;
    return bsearch(&key, pl->items, pl->n, sizeof(char *),
                   cmp_str_ptr) != NULL;
}

static void pl_free(struct path_list *pl)
{
    size_t i;
    for (i = 0; i < pl->n; i++) free(pl->items[i]);
    free(pl->items);
    pl->items = NULL;
    pl->n = pl->cap = 0;
}

/* ------------------------------------------------------------------ */
/* Манифесты                                                          */
/* ------------------------------------------------------------------ */

struct manifest_header {
    char msg[512];
    long time;
    int format;
};

/* Читает заголовок (MSG/TIME/FORMAT) до строки "---".                 */
static int manifest_read_header(FILE *f, struct manifest_header *h)
{
    char line[PATH_BUF + 32];
    memset(h, 0, sizeof *h);
    h->format = 1;

    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!strcmp(line, "---")) return 0;
        if (!strncmp(line, "MSG: ", 5)) {
            strncpy(h->msg, line + 5, sizeof h->msg - 1);
        } else if (!strncmp(line, "TIME: ", 6)) {
            h->time = atol(line + 6);
        } else if (!strncmp(line, "FORMAT: ", 8)) {
            h->format = atoi(line + 8);
        }
    }
    return -1;
}

/* Callback для строк-файлов манифеста (hash, path).                    */
typedef void (*manifest_entry_fn)(const char *hash, const char *path, void *ctx);

static int manifest_read(const char *com_path, struct manifest_header *h,
                         manifest_entry_fn fn, void *ctx)
{
    FILE *f = fopen(com_path, "r");
    char line[PATH_BUF + 32];

    if (!f) return -1;
    if (manifest_read_header(f, h) != 0) { fclose(f); return -1; }

    while (fgets(line, sizeof line, f)) {
        char hash[17];
        line[strcspn(line, "\r\n")] = 0;
        if (strlen(line) < 18) continue;
        memcpy(hash, line, 16);
        hash[16] = 0;
        if (fn) fn(hash, line + 17, ctx);
    }
    fclose(f);
    return 0;
}

/* ------------------------------------------------------------------ */
/* init                                                               */
/* ------------------------------------------------------------------ */

void cmd_init(void)
{
    struct stat st;

    if (stat(SNAP_DIR, &st) == 0) {
        printf("Репозиторий уже инициализирован.\n");
        return;
    }
    mkdir(SNAP_DIR, 0755);
    mkdir(OBJ_DIR, 0755);
    mkdir(COM_DIR, 0755);
    set_head(0);
    printf("Готово! Репозиторий .snap создан (формат v%d).\n", FORMAT_VERSION);
}

/* ------------------------------------------------------------------ */
/* save                                                               */
/* ------------------------------------------------------------------ */

static void walk_save(const char *root, const char *rel,
                      FILE *com, int *count)
{
    char dirpath[PATH_BUF];
    DIR *d;
    struct dirent *e;

    if (*rel) snprintf(dirpath, sizeof dirpath, "%s/%s", root, rel);
    else snprintf(dirpath, sizeof dirpath, "%s", root);

    d = opendir(dirpath);
    if (!d) return;

    while ((e = readdir(d))) {
        char relchild[PATH_BUF];
        char fullpath[PATH_BUF];
        struct stat st;

        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;

        if (*rel) snprintf(relchild, sizeof relchild, "%s/%s", rel, e->d_name);
        else snprintf(relchild, sizeof relchild, "%s", e->d_name);

        snprintf(fullpath, sizeof fullpath, "%s/%s", root, relchild);

        if (lstat(fullpath, &st) != 0) continue;
        if (should_skip(relchild, e->d_name, rel, &st)) continue;
        if (is_ignored(relchild)) continue;

        if (S_ISDIR(st.st_mode)) {
            walk_save(root, relchild, com, count);
        } else if (S_ISREG(st.st_mode)) {
            uint64_t h = hash_file(fullpath, NULL);
            char obj_path[PATH_BUF];
            struct stat ost;

            if (h == 0) continue;
            snprintf(obj_path, sizeof obj_path, "%s/%016llx", OBJ_DIR,
                     (unsigned long long)h);

            if (stat(obj_path, &ost) != 0) {
                if (copy_file(fullpath, obj_path) != 0) continue;
            }
            fprintf(com, "%016llx %s\n", (unsigned long long)h, relchild);
            (*count)++;
        }
    }
    closedir(d);
}

void cmd_save(const char *msg)
{
    int next_ver, file_count = 0;
    char com_path[PATH_BUF], tmp_path[PATH_BUF];
    char clean_msg[512];
    FILE *com;
    char *p;
    time_t now;

    if (acquire_lock() != 0) {
        printf("Занято другим процессом. Попробуй позже.\n");
        return;
    }

    next_ver = get_head() + 1;
    snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, next_ver);
    snprintf(tmp_path, sizeof tmp_path, "%s/%d.snap.tmp", COM_DIR, next_ver);

    com = fopen(tmp_path, "w");
    if (!com) {
        printf("Ошибка: сначала выполните 'snap init'\n");
        release_lock();
        return;
    }

    strncpy(clean_msg, msg, sizeof clean_msg - 1);
    clean_msg[sizeof clean_msg - 1] = 0;
    for (p = clean_msg; *p; p++)
        if (*p == '\n' || *p == '\r') *p = ' ';

    now = time(NULL);
    fprintf(com, "MSG: %s\nFORMAT: %d\nTIME: %ld\n---\n",
            clean_msg, FORMAT_VERSION, (long)now);

    walk_save(".", "", com, &file_count);
    fclose(com);

    if (rename(tmp_path, com_path) != 0) {
        printf("Ошибка сохранения манифеста.\n");
        unlink(tmp_path);
        release_lock();
        return;
    }

    set_head(next_ver);
    release_lock();
    printf("[Версия #%d] Сохранено файлов: %d (%s)\n",
           next_ver, file_count, clean_msg);
}

/* ------------------------------------------------------------------ */
/* log                                                                */
/* ------------------------------------------------------------------ */

void cmd_log(void)
{
    int current = get_head();
    int i;

    if (current == 0) { printf("История пуста.\n"); return; }

    for (i = current; i >= 1; i--) {
        char com_path[PATH_BUF];
        struct manifest_header h;
        FILE *f;

        snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, i);
        f = fopen(com_path, "r");
        if (!f) continue;

        if (manifest_read_header(f, &h) == 0) {
            time_t t = (time_t)h.time;
            char timebuf[64] = "";
            struct tm *tm = localtime(&t);
            if (tm) strftime(timebuf, sizeof timebuf, "%Y-%m-%d %H:%M", tm);
            printf("%s#%d%s  %s  %s%s%s\n",
                   (i == current) ? C_YELLOW : "",
                   i,
                   (i == current) ? C_RESET : "",
                   timebuf,
                   C_CYAN, h.msg, C_RESET);
        }
        fclose(f);
    }
}

/* ------------------------------------------------------------------ */
/* Поиск версии                                                       */
/* ------------------------------------------------------------------ */

static int find_by_name(const char *name)
{
    int current = get_head();
    int i;

    for (i = current; i >= 1; i--) {
        char com_path[PATH_BUF];
        struct manifest_header h;
        FILE *f;

        snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, i);
        f = fopen(com_path, "r");
        if (!f) continue;

        if (manifest_read_header(f, &h) == 0 && !strcmp(h.msg, name)) {
            fclose(f);
            return i;
        }
        fclose(f);
    }
    return -1;
}

static int resolve_version(const char *arg)
{
    if (!strcmp(arg, "latest") || !strcmp(arg, "last"))
        return get_head();
    if (arg[0] >= '0' && arg[0] <= '9')
        return atoi(arg);
    return find_by_name(arg);
}

/* ------------------------------------------------------------------ */
/* walk_clean                                                         */
/* ------------------------------------------------------------------ */

static void walk_clean(const char *root, const char *rel,
                       struct path_list *keep)
{
    char dirpath[PATH_BUF];
    DIR *d;
    struct dirent *e;

    if (*rel) snprintf(dirpath, sizeof dirpath, "%s/%s", root, rel);
    else snprintf(dirpath, sizeof dirpath, "%s", root);

    d = opendir(dirpath);
    if (!d) return;

    while ((e = readdir(d))) {
        char relchild[PATH_BUF];
        char fullpath[PATH_BUF];
        struct stat st;

        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;

        if (*rel) snprintf(relchild, sizeof relchild, "%s/%s", rel, e->d_name);
        else snprintf(relchild, sizeof relchild, "%s", e->d_name);

        snprintf(fullpath, sizeof fullpath, "%s/%s", root, relchild);

        if (lstat(fullpath, &st) != 0) continue;
        if (should_skip(relchild, e->d_name, rel, &st)) continue;
        if (is_ignored(relchild)) continue;

        if (S_ISDIR(st.st_mode)) {
            walk_clean(root, relchild, keep);
        } else if (S_ISREG(st.st_mode)) {
            if (!pl_contains(keep, relchild)) {
                if (unlink(fullpath) == 0)
                    printf("%sD%s  %s\n", C_RED, C_RESET, relchild);
            }
        }
    }
    closedir(d);
}

/* ------------------------------------------------------------------ */
/* apply_version — общая часть restore/switch                          */
/* ------------------------------------------------------------------ */

struct apply_ctx {
    struct path_list *keep;
    int restored;
    int failed;
};

static void apply_cb(const char *hash, const char *filename, void *vctx)
{
    struct apply_ctx *ctx = vctx;
    char obj_path[PATH_BUF];

    if (!is_safe_relpath(filename)) {
        printf("Пропущен небезопасный путь: %s\n", filename);
        ctx->failed++;
        return;
    }

    snprintf(obj_path, sizeof obj_path, "%s/%s", OBJ_DIR, hash);
    make_parent_dirs(filename);
    if (copy_file(obj_path, filename) == 0) {
        pl_add(ctx->keep, filename);
        ctx->restored++;
    } else {
        printf("Не удалось восстановить: %s\n", filename);
        ctx->failed++;
    }
}

static void apply_version(int ver, int clean)
{
    char com_path[PATH_BUF];
    struct manifest_header h;
    struct path_list keep = {0};
    struct apply_ctx ctx = { &keep, 0, 0 };

    snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, ver);
    if (manifest_read(com_path, &h, apply_cb, &ctx) != 0) {
        printf("Версия #%d не найдена.\n", ver);
        return;
    }

    if (clean) {
        if (ctx.failed == 0) {
            pl_sort(&keep);
            walk_clean(".", "", &keep);
        } else {
            printf("Восстановление неполное (%d ошибок)"
                   " — удаление лишних файлов пропущено.\n", ctx.failed);
        }
    }

    pl_free(&keep);

    if (clean)
        printf("Откат выполнен! Восстановлено файлов из версии #%d: %d\n",
               ver, ctx.restored);
    else
        printf("Переключение выполнено! Восстановлено файлов из версии #%d: %d\n",
               ver, ctx.restored);
}

void cmd_restore(int ver) { apply_version(ver, 1); }
void cmd_switch(int ver)  { apply_version(ver, 0); }

/* ------------------------------------------------------------------ */
/* rm                                                                 */
/* ------------------------------------------------------------------ */

static void walk_rm(const char *root, const char *rel,
                    const char *pat, int *count)
{
    char dirpath[PATH_BUF];
    DIR *d;
    struct dirent *e;

    if (*rel) snprintf(dirpath, sizeof dirpath, "%s/%s", root, rel);
    else snprintf(dirpath, sizeof dirpath, "%s", root);

    d = opendir(dirpath);
    if (!d) return;

    while ((e = readdir(d))) {
        char relchild[PATH_BUF];
        char fullpath[PATH_BUF];
        struct stat st;

        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;

        if (*rel) snprintf(relchild, sizeof relchild, "%s/%s", rel, e->d_name);
        else snprintf(relchild, sizeof relchild, "%s", e->d_name);

        snprintf(fullpath, sizeof fullpath, "%s/%s", root, relchild);

        if (lstat(fullpath, &st) != 0) continue;
        if (should_skip(relchild, e->d_name, rel, &st)) continue;

        if (S_ISDIR(st.st_mode)) {
            walk_rm(root, relchild, pat, count);
        } else if (S_ISREG(st.st_mode)) {
            if (fnmatch(pat, relchild, FNM_PATHNAME) == 0 ||
                fnmatch(pat, e->d_name, 0) == 0) {
                if (unlink(fullpath) == 0) {
                    printf("%sR%s  %s\n", C_RED, C_RESET, relchild);
                    (*count)++;
                } else {
                    printf("!  %s\n", relchild);
                }
            }
        }
    }
    closedir(d);
}

void cmd_rm(int argc, char **argv)
{
    int i;
    int removed = 0;

    for (i = 2; i < argc; i++) {
        const char *p = argv[i];

        while (p[0] == '.' && p[1] == '/') p += 2;

        if (!is_safe_relpath(p)) {
            printf("Недопустимый путь: %s\n", argv[i]);
            continue;
        }
        walk_rm(".", "", p, &removed);
    }

    if (removed == 0) printf("Ничего не удалено.\n");
    else printf("Удалено файлов: %d\n", removed);
}

/* ------------------------------------------------------------------ */
/* status / diff — общая логика сравнения                              */
/* ------------------------------------------------------------------ */

struct file_entry {
    char path[PATH_BUF];
    uint64_t hash;
    int seen;
};

static int cmp_entry_path(const void *a, const void *b)
{
    const struct file_entry *ea = (const struct file_entry *)a;
    const struct file_entry *eb = (const struct file_entry *)b;
    return strcmp(ea->path, eb->path);
}

static int cmp_key_path(const void *key, const void *elem)
{
    const char *k = (const char *)key;
    const struct file_entry *e = (const struct file_entry *)elem;
    return strcmp(k, e->path);
}

static void walk_status(const char *root, const char *rel,
                        struct file_entry *entries, size_t n, int *changes)
{
    char dirpath[PATH_BUF];
    DIR *d;
    struct dirent *e;

    if (*rel) snprintf(dirpath, sizeof dirpath, "%s/%s", root, rel);
    else snprintf(dirpath, sizeof dirpath, "%s", root);

    d = opendir(dirpath);
    if (!d) return;

    while ((e = readdir(d))) {
        char relchild[PATH_BUF];
        char fullpath[PATH_BUF];
        struct stat st;

        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;

        if (*rel) snprintf(relchild, sizeof relchild, "%s/%s", rel, e->d_name);
        else snprintf(relchild, sizeof relchild, "%s", e->d_name);

        snprintf(fullpath, sizeof fullpath, "%s/%s", root, relchild);

        if (lstat(fullpath, &st) != 0) continue;
        if (should_skip(relchild, e->d_name, rel, &st)) continue;
        if (is_ignored(relchild)) continue;

        if (S_ISDIR(st.st_mode)) {
            walk_status(root, relchild, entries, n, changes);
        } else if (S_ISREG(st.st_mode)) {
            uint64_t h = hash_file(fullpath, NULL);
            struct file_entry *found = NULL;

            if (n > 0)
                found = bsearch(relchild, entries, n,
                                sizeof(struct file_entry), cmp_key_path);

            if (found != NULL) {
                found->seen = 1;
                if (found->hash != h) {
                    printf("%sM%s  %s\n", C_YELLOW, C_RESET, relchild);
                    (*changes)++;
                }
            } else {
                printf("%sA%s  %s\n", C_GREEN, C_RESET, relchild);
                (*changes)++;
            }
        }
    }
    closedir(d);
}

/* Загружает список файлов из манифеста версии.                        */
static int load_manifest_files(int ver, struct file_entry **out_entries,
                               size_t *out_n)
{
    char com_path[PATH_BUF];
    struct manifest_header h;
    struct file_entry *entries = NULL;
    size_t n = 0, cap = 0;
    char line[PATH_BUF + 32];
    FILE *f;

    snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, ver);
    f = fopen(com_path, "r");
    if (!f) return -1;

    if (manifest_read_header(f, &h) != 0) { fclose(f); return -1; }

    while (fgets(line, sizeof line, f)) {
        char hash[17];
        line[strcspn(line, "\r\n")] = 0;
        if (strlen(line) < 18) continue;

        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            entries = realloc(entries, cap * sizeof(*entries));
        }
        memcpy(hash, line, 16);
        hash[16] = 0;
        strncpy(entries[n].path, line + 17, PATH_BUF - 1);
        entries[n].path[PATH_BUF - 1] = 0;
        entries[n].hash = strtoull(hash, NULL, 16);
        entries[n].seen = 0;
        n++;
    }
    fclose(f);

    *out_entries = entries;
    *out_n = n;
    return 0;
}

static void diff_report(struct file_entry *entries, size_t n, int ver_base)
{
    int changes = 0;
    size_t i;

    if (n > 1)
        qsort(entries, n, sizeof(struct file_entry), cmp_entry_path);

    walk_status(".", "", entries, n, &changes);

    for (i = 0; i < n; i++) {
        if (!entries[i].seen) {
            printf("%sD%s  %s\n", C_RED, C_RESET, entries[i].path);
            changes++;
        }
    }

    if (changes == 0) {
        if (ver_base > 0)
            printf("Изменений относительно #%d нет.\n", ver_base);
        else
            printf("Изменений нет.\n");
    }
}

void cmd_status(void)
{
    int current = get_head();
    struct file_entry *entries;
    size_t n;

    if (current == 0) { printf("Снимков ещё нет.\n"); return; }
    if (load_manifest_files(current, &entries, &n) != 0) {
        printf("Манифест #%d не найден.\n", current);
        return;
    }
    diff_report(entries, n, 0);
    free(entries);
}

void cmd_diff(int ver)
{
    struct file_entry *entries;
    size_t n;

    if (load_manifest_files(ver, &entries, &n) != 0) {
        printf("Версия #%d не найдена.\n", ver);
        return;
    }
    diff_report(entries, n, ver);
    free(entries);
}

/* ------------------------------------------------------------------ */
/* show                                                               */
/* ------------------------------------------------------------------ */

struct show_ctx {
    const char *want;
    int found;
};

static void show_cb(const char *hash, const char *path, void *vctx)
{
    struct show_ctx *ctx = vctx;
    char obj_path[PATH_BUF];
    FILE *f;
    char buf[8192];
    size_t n;

    if (ctx->found) return;
    if (strcmp(path, ctx->want) != 0) return;

    snprintf(obj_path, sizeof obj_path, "%s/%s", OBJ_DIR, hash);
    f = fopen(obj_path, "rb");
    if (!f) return;

    while ((n = fread(buf, 1, sizeof buf, f)) > 0)
        fwrite(buf, 1, n, stdout);
    fclose(f);
    ctx->found = 1;
}

void cmd_show(int ver, const char *path)
{
    char com_path[PATH_BUF];
    struct manifest_header h;
    struct show_ctx ctx = { path, 0 };

    snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, ver);
    if (manifest_read(com_path, &h, show_cb, &ctx) != 0) {
        printf("Версия #%d не найдена.\n", ver);
        return;
    }
    if (!ctx.found)
        printf("Файл '%s' не найден в версии #%d.\n", path, ver);
}

/* ------------------------------------------------------------------ */
/* ls                                                                 */
/* ------------------------------------------------------------------ */

static void ls_cb(const char *hash, const char *path, void *vctx)
{
    int *count = vctx;
    (void)hash;
    printf("%s\n", path);
    (*count)++;
}

void cmd_ls(int ver)
{
    char com_path[PATH_BUF];
    struct manifest_header h;
    int count = 0;

    snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, ver);
    if (manifest_read(com_path, &h, ls_cb, &count) != 0) {
        printf("Версия #%d не найдена.\n", ver);
        return;
    }
    printf("Всего файлов: %d\n", count);
}

/* ------------------------------------------------------------------ */
/* gc                                                                 */
/* ------------------------------------------------------------------ */

struct hash_set {
    char **items;
    size_t n, cap;
};

static void hs_add(struct hash_set *hs, const char *h)
{
    if (hs->n == hs->cap) {
        hs->cap = hs->cap ? hs->cap * 2 : 64;
        hs->items = realloc(hs->items, hs->cap * sizeof(char *));
    }
    hs->items[hs->n++] = strdup(h);
}

static void hs_free(struct hash_set *hs)
{
    size_t i;
    for (i = 0; i < hs->n; i++) free(hs->items[i]);
    free(hs->items);
    hs->items = NULL;
    hs->n = hs->cap = 0;
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(const char **)a, *(const char **)b);
}

static void gc_collect_cb(const char *hash, const char *path, void *vctx)
{
    (void)path;
    hs_add((struct hash_set *)vctx, hash);
}

void cmd_gc(void)
{
    struct hash_set hs = {0};
    DIR *d;
    struct dirent *e;
    int removed = 0, kept = 0, any_bad = 0;

    if (acquire_lock() != 0) {
        printf("Занято другим процессом. Попробуй позже.\n");
        return;
    }

    d = opendir(COM_DIR);
    if (!d) {
        printf("Репозиторий не найден.\n");
        release_lock();
        return;
    }

    while ((e = readdir(d))) {
        char path[PATH_BUF];
        struct manifest_header h;

        if (!strstr(e->d_name, ".snap")) continue;
        if (strstr(e->d_name, ".tmp")) continue;

        snprintf(path, sizeof path, "%s/%s", COM_DIR, e->d_name);
        if (manifest_read(path, &h, gc_collect_cb, &hs) != 0) {
            printf("Ошибка чтения манифеста %s — GC отменён.\n", e->d_name);
            any_bad = 1;
        }
    }
    closedir(d);

    if (any_bad) { hs_free(&hs); release_lock(); return; }

    if (hs.n > 1) qsort(hs.items, hs.n, sizeof(char *), cmp_str);

    d = opendir(OBJ_DIR);
    if (!d) { hs_free(&hs); release_lock(); return; }

    while ((e = readdir(d))) {
        char *key = e->d_name;
        int found;
        char path[PATH_BUF];

        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;

        found = (hs.n > 0) &&
                (bsearch(&key, hs.items, hs.n, sizeof(char *), cmp_str) != NULL);

        if (found) { kept++; continue; }

        snprintf(path, sizeof path, "%s/%s", OBJ_DIR, e->d_name);
        if (unlink(path) == 0) removed++;
    }
    closedir(d);

    hs_free(&hs);
    release_lock();
    printf("GC: удалено %d, оставлено %d объектов.\n", removed, kept);
}

/* ------------------------------------------------------------------ */
/* verify                                                             */
/* ------------------------------------------------------------------ */

struct verify_ctx {
    int ok, bad, missing;
};

static void verify_cb(const char *hash, const char *path, void *vctx)
{
    struct verify_ctx *ctx = vctx;
    char obj_path[PATH_BUF];
    char h2_str[17];
    uint64_t h2;

    snprintf(obj_path, sizeof obj_path, "%s/%s", OBJ_DIR, hash);
    h2 = hash_file(obj_path, NULL);

    if (h2 == 0) {
        printf("%sMISSING%s  %s\n", C_RED, C_RESET, path);
        ctx->missing++;
        return;
    }

    snprintf(h2_str, sizeof h2_str, "%016llx", (unsigned long long)h2);
    if (strcmp(h2_str, hash) != 0) {
        printf("%sCORRUPT%s  %s  (hash mismatch)\n",
               C_RED, C_RESET, path);
        ctx->bad++;
    } else {
        ctx->ok++;
    }
}

void cmd_verify(void)
{
    DIR *d;
    struct dirent *e;
    int ok = 0, bad = 0, missing = 0;

    d = opendir(COM_DIR);
    if (!d) { printf("Репозиторий не найден.\n"); return; }

    while ((e = readdir(d))) {
        char path[PATH_BUF];
        struct manifest_header h;
        struct verify_ctx ctx = {0, 0, 0};

        if (!strstr(e->d_name, ".snap")) continue;
        if (strstr(e->d_name, ".tmp")) continue;

        snprintf(path, sizeof path, "%s/%s", COM_DIR, e->d_name);
        if (manifest_read(path, &h, verify_cb, &ctx) == 0) {
            ok += ctx.ok;
            bad += ctx.bad;
            missing += ctx.missing;
        }
    }
    closedir(d);

    if (bad == 0 && missing == 0)
        printf("%sOK%s: все объекты целы (%d).\n", C_GREEN, C_RESET, ok);
    else
        printf("%sПРОБЛЕМЫ%s: OK=%d, corrupt=%d, missing=%d\n",
               C_RED, C_RESET, ok, bad, missing);
}

/* ------------------------------------------------------------------ */
/* head                                                               */
/* ------------------------------------------------------------------ */

void cmd_head(void)
{
    int current = get_head();
    char com_path[PATH_BUF];
    struct manifest_header h;
    FILE *f;

    if (current == 0) { printf("История пуста.\n"); return; }

    snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, current);
    f = fopen(com_path, "r");
    if (!f) { printf("#%d (манифест не найден)\n", current); return; }

    if (manifest_read_header(f, &h) == 0)
        printf("#%d  %s\n", current, h.msg);
    else
        printf("#%d\n", current);
    fclose(f);
}

/* ------------------------------------------------------------------ */
/* version                                                            */
/* ------------------------------------------------------------------ */

void cmd_version(void)
{
    printf("snap %s (format v%d)\n", VERSION, FORMAT_VERSION);
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

static void print_usage(void)
{
    printf("Использование:\n");
    printf("  snap init                       - создать хранилище версий\n");
    printf("  snap save \"описание\"            - сохранить текущую версию\n");
    printf("  snap log                        - история версий\n");
    printf("  snap status                     - что изменилось с последнего снимка\n");
    printf("  snap restore <N|имя|latest>     - откатиться (удаляет лишние файлы)\n");
    printf("  snap switch  <N|имя|latest>     - переключить файлы (лишние не трогает)\n");
    printf("  snap rm <шаблон>...             - удалить файлы из рабочей копии\n");
    printf("  snap show <N> <file>            - показать файл из снимка\n");
    printf("  snap ls <N>                     - список файлов в снимке\n");
    printf("  snap diff <N>                   - сравнить рабочую копию с версией N\n");
    printf("  snap head                       - показать текущую версию\n");
    printf("  snap gc                         - удалить неиспользуемые объекты\n");
    printf("  snap verify                     - проверить целостность объектов\n");
    printf("  snap --version                  - показать версию\n");
}

int main(int argc, char *argv[])
{
    setup_color();

    if (argc < 2) {
        print_usage();
        return 1;
    }

    if (!strcmp(argv[1], "--version") || !strcmp(argv[1], "-v")) {
        cmd_version();
    } else if (!strcmp(argv[1], "init")) {
        cmd_init();
    } else if (!strcmp(argv[1], "save")) {
        cmd_save(argc >= 3 ? argv[2] : "без описания");
    } else if (!strcmp(argv[1], "log")) {
        cmd_log();
    } else if (!strcmp(argv[1], "status")) {
        cmd_status();
    } else if (!strcmp(argv[1], "head")) {
        cmd_head();
    } else if (!strcmp(argv[1], "restore") || !strcmp(argv[1], "switch")) {
        int ver;
        if (argc < 3) {
            printf("Укажи номер, имя или 'latest'.\n");
            return 1;
        }
        ver = resolve_version(argv[2]);
        if (ver <= 0) {
            printf("Нет подходящей версии '%s'.\n", argv[2]);
            return 1;
        }
        if (!strcmp(argv[1], "restore")) cmd_restore(ver);
        else                              cmd_switch(ver);
    } else if (!strcmp(argv[1], "rm")) {
        if (argc < 3) {
            printf("Укажи путь или шаблон для удаления.\n");
            return 1;
        }
        cmd_rm(argc, argv);
    } else if (!strcmp(argv[1], "show")) {
        int ver;
        if (argc < 4) {
            printf("Использование: snap show <N|имя|latest> <file>\n");
            return 1;
        }
        ver = resolve_version(argv[2]);
        if (ver <= 0) {
            printf("Нет подходящей версии '%s'.\n", argv[2]);
            return 1;
        }
        cmd_show(ver, argv[3]);
    } else if (!strcmp(argv[1], "ls")) {
        int ver;
        if (argc < 3) {
            printf("Использование: snap ls <N|имя|latest>\n");
            return 1;
        }
        ver = resolve_version(argv[2]);
        if (ver <= 0) {
            printf("Нет подходящей версии '%s'.\n", argv[2]);
            return 1;
        }
        cmd_ls(ver);
    } else if (!strcmp(argv[1], "diff")) {
        int ver;
        if (argc < 3) {
            printf("Использование: snap diff <N|имя|latest>\n");
            return 1;
        }
        ver = resolve_version(argv[2]);
        if (ver <= 0) {
            printf("Нет подходящей версии '%s'.\n", argv[2]);
            return 1;
        }
        cmd_diff(ver);
    } else if (!strcmp(argv[1], "gc")) {
        cmd_gc();
    } else if (!strcmp(argv[1], "verify")) {
        cmd_verify();
    } else {
        printf("Неизвестная команда: %s\n", argv[1]);
    }

    return 0;
}
