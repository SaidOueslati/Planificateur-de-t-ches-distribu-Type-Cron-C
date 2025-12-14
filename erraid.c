#define _GNU_SOURCE
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <dirent.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <errno.h>
#include <endian.h>
#include <stdint.h>
#include <signal.h>

#define TASKS_DIR "./tasks"
#define MAX_PATH_LEN 512
#define TYPE_SIMPLE 0x5349
#define TYPE_SEQ 0x5351

volatile sig_atomic_t stop = 0;

typedef struct {
    uint64_t minutes;
    uint32_t hours;
    uint8_t days;
} Timing;

/*gere le signal d'interruption SIGINT pour l'arret propre*/
static void handle_sigint(int sig) {
    (void)sig;
    stop = 1;
}

/*lit un nombnre exacte d'octets a partir d'un descripteur de fichier*/
static ssize_t lire_exact(int fd, void *buf, size_t n) {
    size_t total = 0;
    char *p = (char *)buf;
    while (total < n) {
        ssize_t r = read(fd, p + total, n - total);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) break;
        total += (size_t)r;
    }
    return (ssize_t)total;
}

/*lit une chaine de caracteres encodee en binaire*/
static char *lire_string(int fd) {
    uint32_t len_be;
    if (lire_exact(fd, &len_be, sizeof(len_be)) != (ssize_t)sizeof(len_be)) return NULL;
    uint32_t len = be32toh(len_be);
    char *s = malloc(len + 1);
    if (!s) return NULL;
    if (lire_exact(fd, s, len) != (ssize_t)len) {
        free(s);
        return NULL;
    }
    s[len] = '\0';
    return s;
}

/*lit  et decode la structure de planification binaire timing*/
static int lire_timing(const char *task_id, Timing *t) {
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/%s/timing", TASKS_DIR, task_id);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint64_t raw_min;
    uint32_t raw_hour;
    uint8_t raw_day;
    if (lire_exact(fd, &raw_min, 8) != 8 ||
        lire_exact(fd, &raw_hour, 4) != 4 ||
        lire_exact(fd, &raw_day, 1) != 1) {
        close(fd);
        return -1;
    }
    close(fd);
    t->minutes = be64toh(raw_min);
    t->hours   = be32toh(raw_hour);
    t->days    = raw_day;
    return 0;
}

/*lit l'argument argv encode en binaire*/
static char **lire_argv(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    uint32_t argc_be;
    if (lire_exact(fd, &argc_be, sizeof(argc_be)) != (ssize_t)sizeof(argc_be)) {
        close(fd);
        return NULL;
    }
    uint32_t argc = be32toh(argc_be);
    char **argv = malloc(sizeof(char *) * (argc + 1));
    if (!argv) {
        close(fd);
        return NULL;
    }
    for (uint32_t i = 0; i < argc; i++) {
        argv[i] = lire_string(fd);
        if (!argv[i]) {
            for (uint32_t j = 0; j < i; j++) free(argv[j]);
            free(argv);
            close(fd);
            return NULL;
        }
    }
    argv[argc] = NULL;
    close(fd);
    return argv;
}

static void free_argv(char **argv) {
    if (!argv) return;
    for (int i = 0; argv[i]; i++) free(argv[i]);
    free(argv);
}

static int est_prevu_maintenant(const Timing *t) {
    time_t now = time(NULL);
    struct tm *tm = localtime(&now);
    if (!tm) return 0;
    int m = tm->tm_min;
    if (!(t->minutes & ((uint64_t)1 << m))) return 0;
    if (!(t->hours & ((uint32_t)1 << tm->tm_hour))) return 0;
    if (!(t->days & ((uint8_t)1 << tm->tm_wday))) return 0;
    return 1;
}

static void log_exit_code(const char *task_dir, uint16_t code) {
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/times-exitcodes", task_dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd < 0) return;
    int64_t t = htobe64((int64_t)time(NULL));
    uint16_t c = htobe16(code);
    (void)write(fd, &t, sizeof(t));
    (void)write(fd, &c, sizeof(c));
    close(fd);
}

static int run_simple_command(const char *cmd_dir, int fd_out, int fd_err) {
    char argv_path[MAX_PATH_LEN];
    snprintf(argv_path, sizeof(argv_path), "%s/argv", cmd_dir);
    char **argv = lire_argv(argv_path);
    if (!argv) return 0xFFFF;
    pid_t pid = fork();
    if (pid < 0) {
        free_argv(argv);
        return 0xFFFF;
    }
    if (pid == 0) {
        if (fd_out != -1) dup2(fd_out, STDOUT_FILENO);
        if (fd_err != -1) dup2(fd_err, STDERR_FILENO);
        if (fd_out != -1) close(fd_out);
        if (fd_err != -1) close(fd_err);
        execvp(argv[0], argv);
        exit(0xFFFF);
    }
    int status;
    waitpid(pid, &status, 0);
    free_argv(argv);
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 0xFFFF;
}

static int run_command_tree(const char *dir_cmd, int fd_out, int fd_err) {
    char type_path[MAX_PATH_LEN];
    snprintf(type_path, sizeof(type_path), "%s/type", dir_cmd);
    int fd = open(type_path, O_RDONLY);
    if (fd < 0) return 0xFFFF;
    uint16_t type_be;
    if (lire_exact(fd, &type_be, sizeof(type_be)) != (ssize_t)sizeof(type_be)) {
        close(fd);
        return 0xFFFF;
    }
    close(fd);
    uint16_t type = be16toh(type_be);

    if (type == TYPE_SIMPLE) {
        return run_simple_command(dir_cmd, fd_out, fd_err);
    }

    if (type == TYPE_SEQ) {
        int i = 0;
        int last = 0xFFFF;
        while (1) {
            char sub[MAX_PATH_LEN];
            snprintf(sub, sizeof(sub), "%s/%d", dir_cmd, i);
            struct stat st;
            if (stat(sub, &st) < 0) break;
            if (!S_ISDIR(st.st_mode)) break;
            last = run_command_tree(sub, fd_out, fd_err);
            i++;
        }
        return last;
    }
    return 0xFFFF;
}

static void process_task(const char *task_id) {
    char task_dir[MAX_PATH_LEN];
    snprintf(task_dir, sizeof(task_dir), "%s/%s", TASKS_DIR, task_id);
    char out_path[MAX_PATH_LEN], err_path[MAX_PATH_LEN];
    snprintf(out_path, sizeof(out_path), "%s/stdout", task_dir);
    snprintf(err_path, sizeof(err_path), "%s/stderr", task_dir);
    int fd_out = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int fd_err = open(err_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd_out < 0 || fd_err < 0) {
        if (fd_out >= 0) close(fd_out);
        if (fd_err >= 0) close(fd_err);
        exit(0xFFFF);
    }

    char cmd_root[MAX_PATH_LEN];
    snprintf(cmd_root, sizeof(cmd_root), "%s/cmd", task_dir);
    int exit_code = run_command_tree(cmd_root, fd_out, fd_err);
    log_exit_code(task_dir, (uint16_t)exit_code);
    close(fd_out);
    close(fd_err);
    exit(0);
}

int main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;
    signal(SIGINT, handle_sigint);
    mkdir(TASKS_DIR, 0755);
    time_t now = time(NULL);
    struct tm *tm_now = localtime(&now);
    if (tm_now) {
        int s = 60 - tm_now->tm_sec;
        if (s > 0 && s <= 60) sleep((unsigned)s);
    }

    while (!stop) {
        DIR *d = opendir(TASKS_DIR);
        if (d) {
            struct dirent *entry;
            while ((entry = readdir(d)) != NULL) {
                if (entry->d_name[0] == '.') continue;
                char task_path[MAX_PATH_LEN];
                struct stat st;
                snprintf(task_path, sizeof(task_path), "%s/%s", TASKS_DIR, entry->d_name);
                if (stat(task_path, &st) < 0) continue;
                if (!S_ISDIR(st.st_mode)) continue;
                Timing t;
                if (lire_timing(entry->d_name, &t) == 0) {
                    if (est_prevu_maintenant(&t)) {
                        pid_t pid = fork();
                        if (pid == 0) {
                            closedir(d);
                            process_task(entry->d_name);
                        }
                    }
                }
            }
            closedir(d);
        }
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        time_t end = time(NULL);
        struct tm *tm_end = localtime(&end);
        if (tm_end) {
            int s = 60 - tm_end->tm_sec;
            if (s > 0 && s <= 60) sleep((unsigned)s);
        }
    }
    fprintf(stderr, "erraid: reçu signal de terminaison. Sortie.\n");
    return 0;
}
