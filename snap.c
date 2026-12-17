#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <dirent.h>
#include <sys/stat.h>
#include <time.h>

#define SNAP_DIR ".snap"
#define OBJ_DIR  ".snap/objects"
#define COM_DIR  ".snap/commits"
#define HEAD_FILE ".snap/HEAD"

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
        fwrite(buf, 1, n, out);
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

void cmd_init(void) {
    struct stat st = {0};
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

void cmd_save(const char *msg) {
    int next_ver = get_head() + 1;
    char com_path[256];
    snprintf(com_path, sizeof(com_path), "%s/%d.snap", COM_DIR, next_ver);

    FILE *com = fopen(com_path, "w");
    if (!com) {
        printf("Ошибка: сначала выполните 'snap init'\n");
        return;
    }

    time_t now = time(NULL);
    fprintf(com, "MSG: %s\nTIME: %ld\n---\n", msg, (long)now);

    DIR *d = opendir(".");
    struct dirent *entry;
    int file_count = 0;

    while ((entry = readdir(d)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 ||
            strcmp(entry->d_name, "..") == 0 ||
            strcmp(entry->d_name, SNAP_DIR) == 0 ||
            strcmp(entry->d_name, "snap.exe") == 0) {
            continue;
        }

        struct stat st;
        if (stat(entry->d_name, &st) == 0 && S_ISREG(st.st_mode)) {
            size_t fsize = 0;
            uint64_t h = hash_file(entry->d_name, &fsize);

            char obj_path[256];
            snprintf(obj_path, sizeof(obj_path), "%s/%016llx", OBJ_DIR, (unsigned long long)h);

            struct stat obj_st;
            if (stat(obj_path, &obj_st) != 0) {
                copy_file(entry->d_name, obj_path);
            }

            fprintf(com, "%016llx %s\n", (unsigned long long)h, entry->d_name);
            file_count++;
        }
    }

    closedir(d);
    fclose(com);
    set_head(next_ver);
    printf("[Версия #%d] Сохранено файлов: %d (%s)\n", next_ver, file_count, msg);
}

void cmd_log(void) {
    int current = get_head();
    if (current == 0) {
        printf("История пуста.\n");
        return;
    }

    for (int i = current; i >= 1; i--) {
        char com_path[256], line[512];
        snprintf(com_path, sizeof(com_path), "%s/%d.snap", COM_DIR, i);
        FILE *f = fopen(com_path, "r");
        if (!f) continue;

        if (fgets(line, sizeof(line), f)) {
            line[strcspn(line, "\n")] = 0;
            printf("#%d -> %s\n", i, line + 5);
        }
        fclose(f);
    }
}

void cmd_restore(int ver) {
    char com_path[256];
    snprintf(com_path, sizeof(com_path), "%s/%d.snap", COM_DIR, ver);
    FILE *f = fopen(com_path, "r");
    if (!f) {
        printf("Версия #%d не найдена.\n", ver);
        return;
    }

    char line[512];
    int in_files = 0;
    int restored = 0;

    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\n")] = 0;
        if (strcmp(line, "---") == 0) {
            in_files = 1;
            continue;
        }
        if (in_files && strlen(line) > 17) {
            char hash_str[17];
            strncpy(hash_str, line, 16);
            hash_str[16] = '\0';
            const char *filename = line + 17;

            char obj_path[256];
            snprintf(obj_path, sizeof(obj_path), "%s/%s", OBJ_DIR, hash_str);

            if (copy_file(obj_path, filename) == 0) {
                restored++;
            }
        }
    }
    fclose(f);
    printf("Откат выполнен! Восстановлено файлов из версии #%d: %d\n", ver, restored);
}

int main(int argc, char *argv[]) {
    if (argc < 2) {
        printf("Использование:\n");
        printf("  snap init              - создать хранилище версий\n");
        printf("  snap save \"описание\"   - сохранить текущую версию\n");
        printf("  snap log               - показать историю версий\n");
        printf("  snap restore <номер>   - откатиться к указанной версии\n");
        return 1;
    }

    if (strcmp(argv[1], "init") == 0) {
        cmd_init();
    } else if (strcmp(argv[1], "save") == 0) {
        const char *msg = (argc >= 3) ? argv[2] : "без описания";
        cmd_save(msg);
    } else if (strcmp(argv[1], "log") == 0) {
        cmd_log();
    } else if (strcmp(argv[1], "restore") == 0) {
        if (argc < 3) {
            printf("Укажи номер версии для отката.\n");
            return 1;
        }
        cmd_restore(atoi(argv[2]));
    } else {
        printf("Неизвестная команда: %s\n", argv[1]);
    }

    return 0;
}
