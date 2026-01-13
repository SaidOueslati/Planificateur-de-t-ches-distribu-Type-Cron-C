#define _GNU_SOURCE 
#include <fcntl.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/select.h>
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
#include <getopt.h>

/* --- CONSTANTES --- */
#define MAX_MSG 1024
#define MAX_PATH_LEN 2048
#define TYPE_SIMPLE 0x5349
#define TYPE_SEQ 0x5351
#define DEFAULT_PIPESDIR "/tmp/erraid/pipes" 
#define DEFAULT_RUNDIR   "/tmp/erraid"
#define REQ_PIPE_NAME    "erraid-request-pipe"
#define REP_PIPE_NAME    "erraid-reply-pipe"

#define OP_LIST           0x4c53
#define OP_CREATE         0x4352
#define OP_COMBINE        0x4342
#define OP_REMOVE         0x524d
#define OP_TIMES_EXIT     0x5458
#define OP_STDOUT         0x534f
#define OP_STDERR         0x5345
#define OP_TERM           0x4b49
#define TYPE_SIMPLE       0x5349
#define TYPE_SEQ          0x5351
#define TYPE_PIPE         0x504c
#define TYPE_IF           0x4946

#define ANS_OK            0x4f4b
#define ANS_ERR           0x4552
#define ERR_NOT_FOUND     0x4e46
#define ERR_NO_RUN        0x4e52

/* --- VARIABLES GLOBALES --- */
static char g_pipes_dir[MAX_PATH_LEN];
static char g_run_dir[MAX_PATH_LEN];
static char g_tasks_dir[MAX_PATH_LEN];
static char g_rep_path[MAX_PATH_LEN] = {0};  

volatile sig_atomic_t stop = 0;

typedef struct {
    uint64_t minutes;
    uint32_t hours;
    uint8_t days;
} Timing;

/* --- PROTOTYPES --- */
static void write_all(int fd, const void *buf, size_t n);
static int recursive_rm(const char *path);
static uint64_t get_next_id(void);
static char *lire_string(int fd);

static void make_pipe_path(char *dst, size_t dstsz, const char *pipesdir, const char *name) {
    snprintf(dst, dstsz, "%s/%s", pipesdir, name);
}

static int mkdir_p(const char *path) {
    char tmp[MAX_PATH_LEN];
    char *p = NULL;
    size_t len;
    snprintf(tmp, sizeof(tmp), "%s", path);
    len = strlen(tmp);
    if (tmp[len - 1] == '/') tmp[len - 1] = 0;
    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            if (mkdir(tmp, 0755) < 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    return (mkdir(tmp, 0755) < 0 && errno != EEXIST) ? -1 : 0;
}

static void handle_sigint(int sig) {
    (void)sig;
    stop = 1;
}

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

static int lire_timing(const char *task_id, Timing *t) {
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/%s/timing", g_tasks_dir, task_id);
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
    if (!argv) { close(fd); return NULL; }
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
    write_all(fd, &t, sizeof(t));
    write_all(fd, &c, sizeof(c));
    close(fd);
}

static int run_simple_command(const char *cmd_dir, int fd_out, int fd_err) {
    char argv_path[MAX_PATH_LEN];
    snprintf(argv_path, sizeof(argv_path), "%s/argv", cmd_dir);
    char **argv = lire_argv(argv_path);
    if (!argv) return 0xFFFF;
    pid_t pid = fork();
    if (pid < 0) { free_argv(argv); return 0xFFFF; }
    if (pid == 0) {
        if (fd_out != -1) dup2(fd_out, STDOUT_FILENO);
        if (fd_err != -1) dup2(fd_err, STDERR_FILENO);
        if (fd_out != -1) close(fd_out);
        if (fd_err != -1) close(fd_err);
        for (int i=3; i<1024; i++) close(i); 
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
        close(fd); return 0xFFFF;
    }
    close(fd);
    uint16_t type = be16toh(type_be);

    if (type == TYPE_SIMPLE) return run_simple_command(dir_cmd, fd_out, fd_err);

    if (type == TYPE_SEQ) {
        int i = 0;
        int last = 0xFFFF;
        while (1) {
            char sub[MAX_PATH_LEN];
            snprintf(sub, sizeof(sub), "%s/%d", dir_cmd, i);
            struct stat st;
            if (stat(sub, &st) < 0 || !S_ISDIR(st.st_mode)) break;
            last = run_command_tree(sub, fd_out, fd_err);
            i++;
        }
        return last;
    }
    if (type == TYPE_IF) {
        char sub0[MAX_PATH_LEN];
        snprintf(sub0, sizeof(sub0), "%s/0", dir_cmd);
        int ret = run_command_tree(sub0, fd_out, fd_err);
        char sub_target[MAX_PATH_LEN];
        if (ret == 0) snprintf(sub_target, sizeof(sub_target), "%s/1", dir_cmd);
        else snprintf(sub_target, sizeof(sub_target), "%s/2", dir_cmd);
        struct stat st;
        if (stat(sub_target, &st) == 0 && S_ISDIR(st.st_mode)) {
            return run_command_tree(sub_target, fd_out, fd_err);
        }
        return 0; 
    }
    if (type == TYPE_PIPE) {
        uint32_t n_be;
        if (lire_exact(fd, &n_be, 4) != 4) return 0xFFFF;
        uint32_t n = be32toh(n_be);

        int tube_precedent = -1;
        int dernier_ret = 0;

        for (uint32_t i = 0; i < n; i++) {
            int p[2];
            if (i < n - 1) {
                if (pipe(p) < 0) return 0xFFFF;
            }
            pid_t pid = fork();
            if (pid == 0) {
                if (i > 0) {
                    dup2(tube_precedent, STDIN_FILENO);
                    close(tube_precedent);
                }
                if (i < n - 1) {
                    close(p[0]); 
                    dup2(p[1], STDOUT_FILENO);
                    close(p[1]);
                } else {
                    if (fd_out != -1) dup2(fd_out, STDOUT_FILENO);
                    if (fd_err != -1) dup2(fd_err, STDERR_FILENO);
                }
                char sous_chemin[MAX_PATH_LEN];
                snprintf(sous_chemin, sizeof(sous_chemin), "%s/%u", dir_cmd, i);
                exit(run_command_tree(sous_chemin, -1, -1));
            }
            if (i > 0) close(tube_precedent);
            if (i < n - 1) {
                close(p[1]); 
                tube_precedent = p[0];
            }
            int status;
            waitpid(pid, &status, 0);
            if (WIFEXITED(status)) dernier_ret = WEXITSTATUS(status);
        }
        return dernier_ret;
    }  
    return 0xFFFF;
}

static void process_task(const char *task_id) {
    char task_dir[MAX_PATH_LEN];
    snprintf(task_dir, sizeof(task_dir), "%s/%s", g_tasks_dir, task_id);
    char out_path[MAX_PATH_LEN], err_path[MAX_PATH_LEN];
    snprintf(out_path, sizeof(out_path), "%s/stdout", task_dir);
    snprintf(err_path, sizeof(err_path), "%s/stderr", task_dir);
    int fd_out = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int fd_err = open(err_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    
    char cmd_root[MAX_PATH_LEN];
    snprintf(cmd_root, sizeof(cmd_root), "%s/cmd", task_dir);
    int exit_code = run_command_tree(cmd_root, fd_out, fd_err);
    log_exit_code(task_dir, (uint16_t)exit_code);
    
    if (fd_out >= 0) close(fd_out);
    if (fd_err >= 0) close(fd_err);
    exit(0);
}

static void write_all(int fd, const void *buf, size_t n) {
    const char *p = (const char *)buf;
    size_t off = 0;
    while (off < n) {
        ssize_t w = write(fd, p + off, n - off);
        if (w < 0) {
            if (errno == EINTR) continue;
            break;
        }
        off += (size_t)w;
    }
}

static int recursive_rm(const char *path) {
    struct stat st;
    if (stat(path, &st) < 0) return -1;
    if (!S_ISDIR(st.st_mode)) return unlink(path);
    DIR *d = opendir(path);
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char sub[MAX_PATH_LEN];
        snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
        recursive_rm(sub);
    }
    closedir(d);
    return rmdir(path);
}

static uint64_t get_next_id(void) {
    DIR *d = opendir(g_tasks_dir);
    if (!d) return 1;
    uint64_t max_id = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char *end;
        uint64_t id = strtoull(e->d_name, &end, 10);
        if (*end == '\0' && id > max_id) max_id = id;
    }
    closedir(d);
    return max_id + 1;
}

static void envoyer_reponse_simple(int fd, uint16_t type, uint16_t errcode) {
    if (fd < 0) return;
    uint16_t type_be = htobe16(type);
    write_all(fd, &type_be, sizeof(type_be));
    if (type == ANS_ERR) {
        uint16_t err_be = htobe16(errcode);
        write_all(fd, &err_be, sizeof(err_be));
    }
}

static void handle_create(int fd_req, int fd_rep) {
    uint64_t min_be; uint32_t hour_be; uint8_t day;
    if (lire_exact(fd_req, &min_be, 8) != 8 ||
        lire_exact(fd_req, &hour_be, 4) != 4 ||
        lire_exact(fd_req, &day, 1) != 1) {
        envoyer_reponse_simple(fd_rep, ANS_ERR, 0); return;
    }
    uint32_t argc_be;
    if (lire_exact(fd_req, &argc_be, 4) != 4) {
        envoyer_reponse_simple(fd_rep, ANS_ERR, 0); return;
    }
    uint32_t argc = be32toh(argc_be);
    char **argv = malloc(sizeof(char*) * argc);
    if (!argv) { envoyer_reponse_simple(fd_rep, ANS_ERR, 0); return; }

    for (uint32_t i = 0; i < argc; i++) {
        argv[i] = lire_string(fd_req);
        if (!argv[i]) {
            for (uint32_t j = 0; j < i; j++) free(argv[j]);
            free(argv);
            envoyer_reponse_simple(fd_rep, ANS_ERR, 0); return;
        }
    }

    uint64_t new_id = get_next_id();
    char task_dir[MAX_PATH_LEN];
    snprintf(task_dir, sizeof(task_dir), "%s/%lu", g_tasks_dir, new_id);
    if (mkdir(task_dir, 0755) < 0) {
        for (uint32_t i = 0; i < argc; i++) free(argv[i]);
        free(argv);
        envoyer_reponse_simple(fd_rep, ANS_ERR, 0); return;
    }
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/timing", task_dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        write_all(fd, &min_be, 8); 
        write_all(fd, &hour_be, 4); 
        write_all(fd, &day, 1);
        close(fd);
    }
    snprintf(path, sizeof(path), "%s/cmd", task_dir);
    mkdir(path, 0755);
    snprintf(path, sizeof(path), "%s/cmd/type", task_dir);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        uint16_t type = htobe16(TYPE_SIMPLE);
        write_all(fd, &type, 2);
        close(fd);
    }
    snprintf(path, sizeof(path), "%s/cmd/argv", task_dir);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        write_all(fd, &argc_be, 4);
        for (uint32_t i = 0; i < argc; i++) {
            uint32_t len = strlen(argv[i]);
            uint32_t len_be = htobe32(len);
            write_all(fd, &len_be, 4);
            write_all(fd, argv[i], len);
            free(argv[i]);
        }
        close(fd);
    }
    free(argv);
    envoyer_reponse_simple(fd_rep, ANS_OK, 0);
    uint64_t id_be = htobe64(new_id);
    write_all(fd_rep, &id_be, 8);
}

static void handle_times_exit(int fd_req, int fd_rep) {
    uint64_t id_be;
    if (lire_exact(fd_req, &id_be, 8) != 8) return;
    uint64_t id = be64toh(id_be);
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/%lu/times-exitcodes", g_tasks_dir, id);
    struct stat st;
    if (stat(path, &st) < 0) {
        envoyer_reponse_simple(fd_rep, ANS_ERR, ERR_NOT_FOUND); return;
    }
    uint32_t count = st.st_size / 10;
    uint32_t count_be = htobe32(count);
    envoyer_reponse_simple(fd_rep, ANS_OK, 0);
    write_all(fd_rep, &count_be, 4);
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        char buf[1024] = {0}; 
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            write_all(fd_rep, buf, n);
        }
        close(fd);
    }
}

static void handle_output(int fd_req, int fd_rep, int is_stderr) {
    uint64_t id_be;
    if (lire_exact(fd_req, &id_be, 8) != 8) return;
    uint64_t id = be64toh(id_be);
    
    char task_dir[MAX_PATH_LEN];
    snprintf(task_dir, sizeof(task_dir), "%s/%lu", g_tasks_dir, id);
    if (access(task_dir, F_OK) < 0) {
        envoyer_reponse_simple(fd_rep, ANS_ERR, ERR_NOT_FOUND);
        return;
    }
    
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/%lu/%s", g_tasks_dir, id, is_stderr ? "stderr" : "stdout");
    struct stat st;
    if (stat(path, &st) < 0) {
        envoyer_reponse_simple(fd_rep, ANS_ERR, ERR_NO_RUN);
        return;
    }

    envoyer_reponse_simple(fd_rep, ANS_OK, 0);
    uint32_t len = (uint32_t)st.st_size;
    uint32_t len_be = htobe32(len);
    write_all(fd_rep, &len_be, 4);
    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        char buf[1024] = {0};
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            write_all(fd_rep, buf, n);
        }
        close(fd);
    }
}

static void serialize_command_tree(int fd_out, const char *dir_cmd) {
    char type_path[MAX_PATH_LEN];
    snprintf(type_path, sizeof(type_path), "%s/type", dir_cmd);
    int fd = open(type_path, O_RDONLY);
    if (fd < 0) return;
    uint16_t type_be;
    if (lire_exact(fd, &type_be, 2) != 2) { close(fd); return; }
    close(fd);
    write_all(fd_out, &type_be, 2);
    uint16_t type = be16toh(type_be);

    if (type == TYPE_SIMPLE) {
        char argv_path[MAX_PATH_LEN];
        snprintf(argv_path, sizeof(argv_path), "%s/argv", dir_cmd);
        int fda = open(argv_path, O_RDONLY);
        if (fda >= 0) {
            struct stat st;
            fstat(fda, &st);
            char *buf = calloc(1, st.st_size + 1); 
            if (buf) {
                lire_exact(fda, buf, st.st_size);
                write_all(fd_out, buf, st.st_size);
                free(buf);
            }
            close(fda);
        }
    } 
    else if (type == TYPE_SEQ || type == TYPE_IF) {
        uint32_t count = 0;
        while (1) {
            char sub[MAX_PATH_LEN];
            snprintf(sub, sizeof(sub), "%s/%u", dir_cmd, count);
            struct stat st;
            if (stat(sub, &st) < 0 || !S_ISDIR(st.st_mode)) break;
            count++;
        }
        uint32_t count_be = htobe32(count);
        write_all(fd_out, &count_be, 4);
        for (uint32_t i = 0; i < count; i++) {
            char sub[MAX_PATH_LEN];
            snprintf(sub, sizeof(sub), "%s/%u", dir_cmd, i);
            serialize_command_tree(fd_out, sub);
        }
    }
}

static void handle_list(int fd_rep) {
    struct dirent **namelist;
    int n = scandir(g_tasks_dir, &namelist, NULL, alphasort);
    if (n < 0) { envoyer_reponse_simple(fd_rep, ANS_ERR, 0); return; }

    uint32_t task_count = 0;
    for (int i = 0; i < n; i++) {
        char *end;
        strtoull(namelist[i]->d_name, &end, 10);
        if (namelist[i]->d_name[0] != '.' && *end == '\0') task_count++;
    }

    envoyer_reponse_simple(fd_rep, ANS_OK, 0);
    uint32_t count_be = htobe32(task_count);
    write_all(fd_rep, &count_be, 4);

    for (int i = 0; i < n; i++) {
        char *end;
        uint64_t id = strtoull(namelist[i]->d_name, &end, 10);
        if (namelist[i]->d_name[0] != '.' && *end == '\0') {
            uint64_t id_be = htobe64(id);
            write_all(fd_rep, &id_be, 8);
            char task_dir[MAX_PATH_LEN];
            snprintf(task_dir, sizeof(task_dir), "%s/%s", g_tasks_dir, namelist[i]->d_name);
            char path[MAX_PATH_LEN];
            snprintf(path, sizeof(path), "%s/timing", task_dir);
            int fd = open(path, O_RDONLY);
            char buf[13] = {0}; 
            if (fd >= 0) {
                lire_exact(fd, buf, 13);
                close(fd);
            }
            write_all(fd_rep, buf, 13);
            snprintf(path, sizeof(path), "%s/cmd", task_dir);
            serialize_command_tree(fd_rep, path);
        }
        free(namelist[i]);
    }
    free(namelist);
}

static void traiter_requete(int fd_req, const char *rep_path) {
    uint16_t opcode_be;
    ssize_t n = lire_exact(fd_req, &opcode_be, 2);
    if (n != 2) return; 

    int fd_rep = open(rep_path, O_WRONLY);
    if (fd_rep < 0) return;

    uint16_t opcode = be16toh(opcode_be);
    switch (opcode) {
        case OP_TERM:
            envoyer_reponse_simple(fd_rep, ANS_OK, 0);
            stop = 1;
            break;
        case OP_CREATE:
            handle_create(fd_req, fd_rep);
            break;
        case OP_REMOVE: {
            uint64_t id_be;
            if (lire_exact(fd_req, &id_be, 8) == 8) {
                uint64_t id = be64toh(id_be);
                char path[MAX_PATH_LEN];
                snprintf(path, sizeof(path), "%s/%lu", g_tasks_dir, id);
                if (recursive_rm(path) == 0) envoyer_reponse_simple(fd_rep, ANS_OK, 0);
                else envoyer_reponse_simple(fd_rep, ANS_ERR, ERR_NOT_FOUND);
            }
        } break;
        case OP_LIST:
            handle_list(fd_rep);
            break;
        case OP_TIMES_EXIT:
            handle_times_exit(fd_req, fd_rep);
            break;
        case OP_STDOUT:
            handle_output(fd_req, fd_rep, 0);
            break;
        case OP_STDERR:
            handle_output(fd_req, fd_rep, 1);
            break;
        default:
            envoyer_reponse_simple(fd_rep, ANS_ERR, ERR_NOT_FOUND);
            break;
    }
    close(fd_rep);
}

int main(int argc, char *argv[]) {
    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);
    signal(SIGPIPE, SIG_IGN); 

    strncpy(g_run_dir, DEFAULT_RUNDIR, sizeof(g_run_dir));
    g_pipes_dir[0] = '\0'; 
    int foreground = 1; 
    int opt;

    while ((opt = getopt(argc, argv, "P:R:Fp:r:")) != -1) {
        switch (opt) {
            case 'P': case 'p': snprintf(g_pipes_dir, sizeof(g_pipes_dir), "%s", optarg); break;
            case 'R': case 'r': snprintf(g_run_dir, sizeof(g_run_dir), "%s", optarg); break;
            case 'F': foreground = 1; break;
            default: return 1;
        }
    }
    if (g_pipes_dir[0] == '\0') snprintf(g_pipes_dir, sizeof(g_pipes_dir), "%s/pipes", g_run_dir);
    snprintf(g_tasks_dir, sizeof(g_tasks_dir), "%s/tasks", g_run_dir);

    if (mkdir_p(g_run_dir) < 0) return 1;
    if (mkdir_p(g_tasks_dir) < 0) return 1;
    if (mkdir_p(g_pipes_dir) < 0) return 1;

    char req_path[MAX_PATH_LEN];
    make_pipe_path(req_path, sizeof(req_path), g_pipes_dir, REQ_PIPE_NAME);
    make_pipe_path(g_rep_path, sizeof(g_rep_path), g_pipes_dir, REP_PIPE_NAME);
    
    if (mkfifo(req_path, 0644) < 0 && errno != EEXIST) return 1;
    if (mkfifo(g_rep_path, 0644) < 0 && errno != EEXIST) return 1;

    int fd_req = open(req_path, O_RDONLY | O_NONBLOCK);
    if (fd_req < 0) return 1;
    
    int flags = fcntl(fd_req, F_GETFL);
    fcntl(fd_req, F_SETFL, flags & ~O_NONBLOCK);

    int fd_req_w = open(req_path, O_WRONLY | O_NONBLOCK);
    (void)fd_req_w;

    if (!foreground) {
        if (fork() != 0) exit(0);
        setsid(); 
    }

    fprintf(stderr, "[INFO] Erraid demarre. Run: %s\n", g_run_dir);

    /* --- CORRECTION FINALE : Initialisation à l'heure ACTUELLE --- */
    /* Cela évite d'exécuter des tâches "pour maintenant" dès le lancement */
    /* Le démon attendra sagement que la minute change. */
    long last_checked_minute = (long)(time(NULL) / 60);

    while (!stop) {
        time_t now = time(NULL);
        struct tm *tm_info = localtime(&now);
        int timeout_sec = 1;
        
        long current_minute = (long)(now / 60);

        if (tm_info) {
            timeout_sec = 60 - tm_info->tm_sec;
            if (timeout_sec <= 0 || timeout_sec > 60) timeout_sec = 1;
        }

        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(fd_req, &rfds);

        struct timeval tv;
        tv.tv_sec = timeout_sec;
        tv.tv_usec = 0;

        int sr = select(fd_req + 1, &rfds, NULL, NULL, &tv);
        
        if (sr > 0 && FD_ISSET(fd_req, &rfds)) {
            traiter_requete(fd_req, g_rep_path);
        }

        if (current_minute > last_checked_minute) {
            DIR *d = opendir(g_tasks_dir);
            if (d) {
                struct dirent *entry;
                while ((entry = readdir(d)) != NULL) {
                    if (entry->d_name[0] == '.') continue;
                    char task_path[MAX_PATH_LEN];
                    struct stat st;
                    snprintf(task_path, sizeof(task_path), "%s/%s", g_tasks_dir, entry->d_name);
                    if (stat(task_path, &st) < 0 || !S_ISDIR(st.st_mode)) continue;

                    Timing t;
                    if (lire_timing(entry->d_name, &t) == 0) {
                        if (est_prevu_maintenant(&t)) {
                            pid_t pid = fork();
                            if (pid == 0) {
                                closedir(d);
                                close(fd_req);
                                if (fd_req_w >= 0) close(fd_req_w);
                                process_task(entry->d_name);
                            }
                        }
                    }
                }
                closedir(d);
            }
            last_checked_minute = current_minute;
        }
        
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
    }

    close(fd_req);
    if (fd_req_w >= 0) close(fd_req_w);
    unlink(req_path);
    unlink(g_rep_path);
    return 0;
}