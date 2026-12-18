/* snap — минималистичная система контроля версий на чистом C.
 * Версия 0.2.1
 *
 * Команды:
 *   snap init                    - создать хранилище .snap/
 *   snap save "описание"         - сохранить снимок проекта
 *   snap log                     - показать историю снимков
 *   snap status                  - что изменилось с последнего снимка
 *   snap restore <N|имя|latest>  - откатить проект к снимку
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

#define VERSION     "0.2.1"
#define SNAP_DIR    ".snap"
#define OBJ_DIR     ".snap/objects"
#define COM_DIR     ".snap/commits"
#define HEAD_FILE   ".snap/HEAD"
#define PATH_BUF    2048

uint64_t hash_file(const char *filepath, size_t *out_size) {
    FILE *f = fopen(filepath, "rb");
    if (!f) return 0;

    uint64_t hash = 14695981039346656037ULL;
    unsigned char buf[4096];
    size_t n, total = 0;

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

int copy_file(const char *src, const char *dst) {
    FILE *in = fopen(src, "rb");
    if (!in) return -1;
    FILE *out = fopen(dst, "wb");
    if (!out) { fclose(in); return -1; }

    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0) {
        if (fwrite(buf, 1, n, out) != n) {
            fclose(in); fclose(out); return -1;
        }
    }
    fclose(in);
    fclose(out);
    return 0;
}

int get_head(void) {
    FILE *f = fopen(HEAD_FILE, "r");
    if (!f) return 0;
    int ver = 0;
    fscanf(f, "%d", &ver);
    fclose(f);
    return ver;
}

void set_head(int ver) {
    FILE *f = fopen(HEAD_FILE, "w");
    if (f) {
        fprintf(f, "%d\n", ver);
        fclose(f);
    }
}

static int should_skip(const char *relchild, const char *dname,
                       const char *rel, const struct stat *st) {
    if (!strcmp(relchild, ".snap")) return 1;
    if (!strcmp(relchild, ".snapignore")) return 1;
    if (*rel == '\0' && S_ISREG(st->st_mode) &&
        (!strcmp(dname, "snap") || !strcmp(dname, "snap.exe"))) return 1;
    return 0;
}

static int is_ignored(const char *path) {
    FILE *f = fopen(".snapignore", "r");
    if (!f) return 0;
    char pat[512];
    int hit = 0;
    while (fgets(pat, sizeof pat, f)) {
        pat[strcspn(pat, "\r\n")] = 0;
        if (!pat[0] || pat[0] == '#') continue;
        char clean[512];
        strncpy(clean, pat, sizeof clean - 1);
        clean[sizeof clean - 1] = 0;
        size_t cl = strlen(clean);
        if (cl > 0 && clean[cl - 1] == '/') clean[cl - 1] = 0;

        if (fnmatch(clean, path, FNM_PATHNAME) == 0) { hit = 1; break; }

        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        if (fnmatch(clean, base, 0) == 0) { hit = 1; break; }
    }
    fclose(f);
    return hit;
}

static int is_safe_relpath(const char *p) {
    if (!p || !*p) return 0;
    if (p[0] == '/') return 0;
    const char *c = p;
    while (*c) {
        const char *seg_end = c;
        while (*seg_end && *seg_end != '/') seg_end++;
        size_t len = seg_end - c;
        if (len == 2 && c[0] == '.' && c[1] == '.') return 0;
        if (*seg_end == '/') c = seg_end + 1;
        else break;
    }
    return 1;
}

static void make_parent_dirs(const char *path) {
    char buf[PATH_BUF];
    strncpy(buf, path, sizeof buf - 1);
    buf[sizeof buf - 1] = 0;
    for (char *p = buf + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            mkdir(buf, 0755);
            *p = '/';
        }
    }
}

struct path_list {
    char **items;
    size_t n, cap;
};

static void pl_add(struct path_list *pl, const char *s) {
    if (pl->n == pl->cap) {
        pl->cap = pl->cap ? pl->cap * 2 : 64;
        pl->items = realloc(pl->items, pl->cap * sizeof(char *));
    }
    pl->items[pl->n++] = strdup(s);
}

static int pl_contains(struct path_list *pl, const char *s) {
    for (size_t i = 0; i < pl->n; i++)
        if (strcmp(pl->items[i], s) == 0) return 1;
    return 0;
}

static void pl_free(struct path_list *pl) {
    for (size_t i = 0; i < pl->n; i++) free(pl->items[i]);
    free(pl->items);
    pl->items = NULL; pl->n = pl->cap = 0;
}

void cmd_init(void) {
    struct stat st;
    if (stat(SNAP_DIR, &st) == 0) {
        printf("Репозиторий уже инициализирован.\n");
        return;
    }
    mkdir(SNAP_DIR, 0755);
    mkdir(OBJ_DIR, 0755);
    mkdir(COM_DIR, 0755);
    set_head(0);
    printf("Готово! Репозиторий .snap создан.\n");
}

static void walk_save(const char *root, const char *rel, FILE *com, int *count) {
    char dirpath[PATH_BUF];
    if (*rel) snprintf(dirpath, sizeof dirpath, "%s/%s", root, rel);
    else snprintf(dirpath, sizeof dirpath, "%s", root);

    DIR *d = opendir(dirpath);
    if (!d) return;

    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;

        char relchild[PATH_BUF];
        if (*rel) snprintf(relchild, sizeof relchild, "%s/%s", rel, e->d_name);
        else snprintf(relchild, sizeof relchild, "%s", e->d_name);

        char fullpath[PATH_BUF];
        snprintf(fullpath, sizeof fullpath, "%s/%s", root, relchild);

        struct stat st;
        if (lstat(fullpath, &st) != 0) continue;

        if (should_skip(relchild, e->d_name, rel, &st)) continue;
        if (is_ignored(relchild)) continue;

        if (S_ISDIR(st.st_mode)) {
            walk_save(root, relchild, com, count);
        } else if (S_ISREG(st.st_mode)) {
            uint64_t h = hash_file(fullpath, NULL);
            if (h == 0) continue;

            char obj_path[PATH_BUF];
            snprintf(obj_path, sizeof obj_path, "%s/%016llx", OBJ_DIR,
                     (unsigned long long)h);

            struct stat ost;
            if (stat(obj_path, &ost) != 0) {
                if (copy_file(fullpath, obj_path) != 0) continue;
            }

            fprintf(com, "%016llx %s\n", (unsigned long long)h, relchild);
            (*count)++;
        }
    }
    closedir(d);
}

void cmd_save(const char *msg) {
    int next_ver = get_head() + 1;
    char com_path[PATH_BUF];
    snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, next_ver);

    FILE *com = fopen(com_path, "w");
    if (!com) {
        printf("Ошибка: сначала выполните 'snap init'\n");
        return;
    }

    char clean_msg[512];
    strncpy(clean_msg, msg, sizeof clean_msg - 1);
    clean_msg[sizeof clean_msg - 1] = 0;
    for (char *p = clean_msg; *p; p++)
        if (*p == '\n' || *p == '\r') *p = ' ';

    time_t now = time(NULL);
    fprintf(com, "MSG: %s\nTIME: %ld\n---\n", clean_msg, (long)now);

    int file_count = 0;
    walk_save(".", "", com, &file_count);

    fclose(com);
    set_head(next_ver);
    printf("[Версия #%d] Сохранено файлов: %d (%s)\n",
           next_ver, file_count, clean_msg);
}

void cmd_log(void) {
    int current = get_head();
    if (current == 0) { printf("История пуста.\n"); return; }

    for (int i = current; i >= 1; i--) {
        char com_path[PATH_BUF], line[512];
        snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, i);
        FILE *f = fopen(com_path, "r");
        if (!f) continue;

        if (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\r\n")] = 0;
            printf("#%d -> %s\n", i, line + 5);
        }
        fclose(f);
    }
}

static int find_by_name(const char *name) {
    int current = get_head();
    for (int i = current; i >= 1; i--) {
        char com_path[PATH_BUF], line[512];
        snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, i);
        FILE *f = fopen(com_path, "r");
        if (!f) continue;
        if (fgets(line, sizeof line, f)) {
            line[strcspn(line, "\r\n")] = 0;
            if (strncmp(line, "MSG: ", 5) == 0 && strcmp(line + 5, name) == 0) {
                fclose(f);
                return i;
            }
        }
        fclose(f);
    }
    return -1;
}

static void walk_clean(const char *root, const char *rel, struct path_list *keep) {
    char dirpath[PATH_BUF];
    if (*rel) snprintf(dirpath, sizeof dirpath, "%s/%s", root, rel);
    else snprintf(dirpath, sizeof dirpath, "%s", root);

    DIR *d = opendir(dirpath);
    if (!d) return;

    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;

        char relchild[PATH_BUF];
        if (*rel) snprintf(relchild, sizeof relchild, "%s/%s", rel, e->d_name);
        else snprintf(relchild, sizeof relchild, "%s", e->d_name);

        char fullpath[PATH_BUF];
        snprintf(fullpath, sizeof fullpath, "%s/%s", root, relchild);

        struct stat st;
        if (lstat(fullpath, &st) != 0) continue;

        if (should_skip(relchild, e->d_name, rel, &st)) continue;

        if (S_ISDIR(st.st_mode)) {
            walk_clean(root, relchild, keep);
        } else if (S_ISREG(st.st_mode)) {
            if (!pl_contains(keep, relchild)) {
                if (unlink(fullpath) == 0) printf("D  %s\n", relchild);
            }
        }
    }
    closedir(d);
}

void cmd_restore(int ver) {
    char com_path[PATH_BUF];
    snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, ver);
    FILE *f = fopen(com_path, "r");
    if (!f) {
        printf("Версия #%d не найдена.\n", ver);
        return;
    }

    char line[PATH_BUF + 32];
    int in_files = 0;
    int restored = 0, failed = 0;
    struct path_list keep = {0};

    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!in_files) {
            if (strcmp(line, "---") == 0) in_files = 1;
            continue;
        }
        if (strlen(line) < 18) continue;

        char hash_str[17];
        memcpy(hash_str, line, 16); hash_str[16] = 0;
        const char *filename = line + 17;

        if (!is_safe_relpath(filename)) {
            printf("Пропущен небезопасный путь: %s\n", filename);
            failed++;
            continue;
        }

        char obj_path[PATH_BUF];
        snprintf(obj_path, sizeof obj_path, "%s/%s", OBJ_DIR, hash_str);

        make_parent_dirs(filename);
        if (copy_file(obj_path, filename) == 0) {
            pl_add(&keep, filename);
            restored++;
        } else {
            printf("Не удалось восстановить: %s\n", filename);
            failed++;
        }
    }
    fclose(f);

    if (failed == 0) {
        walk_clean(".", "", &keep);
    } else {
        printf("Восстановление неполное (%d ошибок) — удаление лишних файлов пропущено.\n", failed);
    }

    pl_free(&keep);
    printf("Откат выполнен! Восстановлено файлов из версии #%d: %d\n", ver, restored);
}

struct file_entry {
    char path[PATH_BUF];
    uint64_t hash;
    int seen;
};

static void walk_status(const char *root, const char *rel,
                        struct file_entry *entries, size_t n, int *changes) {
    char dirpath[PATH_BUF];
    if (*rel) snprintf(dirpath, sizeof dirpath, "%s/%s", root, rel);
    else snprintf(dirpath, sizeof dirpath, "%s", root);

    DIR *d = opendir(dirpath);
    if (!d) return;

    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;

        char relchild[PATH_BUF];
        if (*rel) snprintf(relchild, sizeof relchild, "%s/%s", rel, e->d_name);
        else snprintf(relchild, sizeof relchild, "%s", e->d_name);

        char fullpath[PATH_BUF];
        snprintf(fullpath, sizeof fullpath, "%s/%s", root, relchild);

        struct stat st;
        if (lstat(fullpath, &st) != 0) continue;

        if (should_skip(relchild, e->d_name, rel, &st)) continue;
        if (is_ignored(relchild)) continue;

        if (S_ISDIR(st.st_mode)) {
            walk_status(root, relchild, entries, n, changes);
        } else if (S_ISREG(st.st_mode)) {
            uint64_t h = hash_file(fullpath, NULL);
            int found = 0;
            for (size_t i = 0; i < n; i++) {
                if (strcmp(entries[i].path, relchild) == 0) {
                    entries[i].seen = 1;
                    found = 1;
                    if (entries[i].hash != h) {
                        printf("M  %s\n", relchild);
                        (*changes)++;
                    }
                    break;
                }
            }
            if (!found) {
                printf("A  %s\n", relchild);
                (*changes)++;
            }
        }
    }
    closedir(d);
}

void cmd_status(void) {
    int current = get_head();
    if (current == 0) { printf("Снимков ещё нет.\n"); return; }

    char com_path[PATH_BUF];
    snprintf(com_path, sizeof com_path, "%s/%d.snap", COM_DIR, current);
    FILE *f = fopen(com_path, "r");
    if (!f) { printf("Манифест #%d не найден.\n", current); return; }

    struct file_entry *entries = NULL;
    size_t n = 0, cap = 0;
    char line[PATH_BUF + 32];
    int in_files = 0;

    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!in_files) {
            if (strcmp(line, "---") == 0) in_files = 1;
            continue;
        }
        if (strlen(line) < 18) continue;

        if (n == cap) {
            cap = cap ? cap * 2 : 64;
            entries = realloc(entries, cap * sizeof(*entries));
        }
        char hash_str[17];
        memcpy(hash_str, line, 16); hash_str[16] = 0;
        strncpy(entries[n].path, line + 17, sizeof entries[n].path - 1);
        entries[n].path[sizeof entries[n].path - 1] = 0;
        entries[n].hash = strtoull(hash_str, NULL, 16);
        entries[n].seen = 0;
        n++;
    }
    fclose(f);

    int changes = 0;
    walk_status(".", "", entries, n, &changes);

    for (size_t i = 0; i < n; i++) {
        if (!entries[i].seen) {
            printf("D  %s\n", entries[i].path);
            changes++;
        }
    }

    if (changes == 0) printf("Изменений нет.\n");
    free(entries);
}

void cmd_version(void) {
    printf("snap %s\n", VERSION);
}

int main(int argc, char *argv[]) {
    if (argc < 2) {
        printf("Использование:\n");
        printf("  snap init                    - создать хранилище версий\n");
        printf("  snap save \"описание\"         - сохранить текущую версию\n");
        printf("  snap log                     - история версий\n");
        printf("  snap status                  - что изменилось с последнего снимка\n");
        printf("  snap restore <N|имя|latest>  - откатиться к указанной версии\n");
        printf("  snap --version               - показать версию\n");
        return 1;
    }

    if (strcmp(argv[1], "--version") == 0 || strcmp(argv[1], "-v") == 0) {
        cmd_version();
    } else if (strcmp(argv[1], "init") == 0) {
        cmd_init();
    } else if (strcmp(argv[1], "save") == 0) {
        const char *msg = (argc >= 3) ? argv[2] : "без описания";
        cmd_save(msg);
    } else if (strcmp(argv[1], "log") == 0) {
        cmd_log();
    } else if (strcmp(argv[1], "status") == 0) {
        cmd_status();
    } else if (strcmp(argv[1], "restore") == 0) {
        if (argc < 3) {
            printf("Укажи номер, имя или 'latest'.\n");
            return 1;
        }
        int ver = -1;
        if (strcmp(argv[2], "latest") == 0 || strcmp(argv[2], "last") == 0) {
            ver = get_head();
        } else if (argv[2][0] >= '0' && argv[2][0] <= '9') {
            ver = atoi(argv[2]);
        } else {
            ver = find_by_name(argv[2]);
            if (ver < 0) {
                printf("Версия '%s' не найдена.\n", argv[2]);
                return 1;
            }
        }
        if (ver <= 0) {
            printf("Нет подходящей версии для отката.\n");
            return 1;
        }
        cmd_restore(ver);
    } else {
        printf("Неизвестная команда: %s\n", argv[1]);
    }

    return 0;
}
