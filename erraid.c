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

#define DEFAULT_PIPESDIR "./pipes"  /* temporaire, à remplacer plus tard par -P */
#define REQ_PIPE_NAME  "erraid-request-pipe"
#define REP_PIPE_NAME  "erraid-reply-pipe"
#define MAX_MSG 1024
#define TASKS_DIR "./tasks"
#define MAX_PATH_LEN 512
#define TYPE_SIMPLE 0x5349
#define TYPE_SEQ 0x5351



volatile sig_atomic_t stop = 0;
static int g_fd_rep = -1;


typedef struct {
    uint64_t minutes;
    uint32_t hours;
    uint8_t days;
} Timing;

/* Fonctions de consultation  :
 * - format_list_tasks : retourne une chaîne listant toutes les tâches.
 * - format_task_info  : retourne des infos sur une tâche donnée.
 * - format_task_history : retourne l'historique (times-exitcodes) d'une tâche.
 * La chaîne retournée doit être libérée avec free() par l'appelant.
 */
static char *format_list_tasks(void);
static char *format_task_info(const char *task_id);
static char *format_task_history(const char *task_id);

static void make_pipe_path(char *dst, size_t dstsz, const char *pipesdir, const char *name) {
    snprintf(dst, dstsz, "%s/%s", pipesdir, name);
}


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

/* Construit une chaîne listant toutes les tâches présentes dans TASKS_DIR.
 * Format simple : une ligne par tâche, contenant seulement son id.
 * Retour : pointeur sur une chaîne allouée dynamiquement, à free() par l'appelant.
 * En cas d'erreur, retourne NULL.
 */
static char *format_list_tasks(void) {
    DIR *d = opendir(TASKS_DIR);
    if (!d) return NULL;

    /* Buffer dynamique pour stocker progressivement le résultat. */
    size_t cap = 1024;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        closedir(d);
        return NULL;
    }
    buf[0] = '\0';

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        /* Ignorer les entrées . et .. et les fichiers cachés. */
        if (entry->d_name[0] == '.') continue;

        char task_path[MAX_PATH_LEN];
        struct stat st;
        snprintf(task_path, sizeof(task_path), "%s/%s", TASKS_DIR, entry->d_name);
        if (stat(task_path, &st) < 0) continue;
        if (!S_ISDIR(st.st_mode)) continue; /* On ne garde que les répertoires de tâches. */

        /* Ligne ajoutée au résultat pour cette tâche. */
        char line[256];
        snprintf(line, sizeof(line), "%s\n", entry->d_name);

        size_t l = strlen(line);
        /* Réallouer si le buffer est trop petit. */
        if (len + l + 1 > cap) {
            cap *= 2;
            char *nbuf = realloc(buf, cap);
            if (!nbuf) {
                free(buf);
                closedir(d);
                return NULL;
            }
            buf = nbuf;
        }
        memcpy(buf + len, line, l);
        len += l;
        buf[len] = '\0';
    }
    closedir(d);
    return buf;
}


/* Construit une chaîne contenant des informations sur une tâche donnée.
 * Pour l'instant : id + valeurs brutes du timing (minutes/heures/jours).
 * Retour : chaîne allouée dynamiquement à free() par l'appelant.
 * En cas d'erreur (tâche introuvable, timing illisible), retourne un message d'erreur.
 */
static char *format_task_info(const char *task_id) {
    char task_dir[MAX_PATH_LEN];
    snprintf(task_dir, sizeof(task_dir), "%s/%s", TASKS_DIR, task_id);
    struct stat st;

    /* Vérifier que la tâche existe bien et que c'est un répertoire. */
    if (stat(task_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
        return strdup("ERROR: task not found\n");
    }

    Timing t;
    /* Lire le fichier binaire timing associé à cette tâche. */
    if (lire_timing(task_id, &t) != 0) {
        return strdup("ERROR: cannot read timing\n");
    }

    /* Buffer pour formater les infos. On reste simple pour l'instant. */
    char *buf = malloc(256);
    if (!buf) return NULL;
    snprintf(buf, 256,
             "TASK %s\nMINUTES: 0x%016lx\nHOURS: 0x%08x\nDAYS: 0x%02x\n",
             task_id,
             (unsigned long)t.minutes,
             (unsigned int)t.hours,
             (unsigned int)t.days);
    return buf;
}

/* Construit une chaîne décrivant l'historique d'exécution d'une tâche.
 * Lit le fichier binaire times-exitcodes (timestamp + code de sortie).
 * Chaque ligne produite aura le format :
 *   YYYY-MM-DD HH:MM:SS EXIT=code
 * Retour : chaîne allouée dynamiquement à free() par l'appelant.
 * Si la tâche n'existe pas : "ERROR: task not found\n"
 * Si pas d'historique : "ERROR: no history\n"
 */
static char *format_task_history(const char *task_id) {
    char task_dir[MAX_PATH_LEN];
    snprintf(task_dir, sizeof(task_dir), "%s/%s", TASKS_DIR, task_id);

    struct stat st;
    /* Vérifier que la tâche existe. */
    if (stat(task_dir, &st) < 0 || !S_ISDIR(st.st_mode)) {
        return strdup("ERROR: task not found\n");
    }

    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/times-exitcodes", task_dir);
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        /* Pas d'historique : on renvoie un message explicite. */
        return strdup("ERROR: no history\n");
    }

    /* Buffer dynamique pour accumuler l'historique formaté. */
    size_t cap = 1024;
    size_t len = 0;
    char *buf = malloc(cap);
    if (!buf) {
        close(fd);
        return NULL;
    }
    buf[0] = '\0';

    while (1) {
        int64_t t_be;
        uint16_t c_be;

        /* Lecture d'un enregistrement (timestamp + code de sortie). */
        ssize_t r1 = lire_exact(fd, &t_be, sizeof(t_be));
        if (r1 == 0) break;  /* fin de fichier */
        if (r1 != (ssize_t)sizeof(t_be)) break;
        if (lire_exact(fd, &c_be, sizeof(c_be)) != (ssize_t)sizeof(c_be)) break;

        int64_t t = be64toh(t_be);
        uint16_t c = be16toh(c_be);

        /* Conversion du timestamp en date/heure lisible. */
        time_t tt = (time_t)t;
        struct tm *tm = localtime(&tt);
        char timebuf[64];
        if (tm) {
            strftime(timebuf, sizeof(timebuf), "%Y-%m-%d %H:%M:%S", tm);
        } else {
            snprintf(timebuf, sizeof(timebuf), "UNKNOWN_TIME");
        }

        /* Ligne texte pour cet enregistrement. */
        char line[128];
        snprintf(line, sizeof(line), "%s EXIT=%u\n", timebuf, (unsigned)c);

        size_t l = strlen(line);
        /* Réalloue si nécessaire pour ajouter la nouvelle ligne. */
        if (len + l + 1 > cap) {
            cap *= 2;
            char *nbuf = realloc(buf, cap);
            if (!nbuf) {
                free(buf);
                close(fd);
                return NULL;
            }
            buf = nbuf;
        }
        memcpy(buf + len, line, l);
        len += l;
        buf[len] = '\0';
    }
    close(fd);
    return buf;
}

/* Ecrit exactement n octets (gère EINTR) */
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

/* Envoie une réponse au client dans sa FIFO */
static char g_rep_path[MAX_PATH_LEN] = {0};  /* à mettre en global, en haut */

static void reply_to_client(const char *payload, int is_error) {
    if (g_fd_rep < 0) {
        g_fd_rep = open(g_rep_path, O_WRONLY | O_NONBLOCK);
        if (g_fd_rep < 0) return; /* toujours pas de lecteur */
    }

    if (is_error) write_all(g_fd_rep, "ERR\n", 4);
    else write_all(g_fd_rep, "OK\n", 3);

    if (payload) write_all(g_fd_rep, payload, strlen(payload));
}



/* Traite une requête (une ligne) reçue sur la FIFO */
static void handle_request_line(char *line) {
    line[strcspn(line, "\n")] = '\0';

    char cmd[16] = {0};
    char arg1[256] = {0};

    /* On ne lit plus de reply_fifo : réponse via erraid-reply-pipe */
    int n = sscanf(line, "%15s %255s", cmd, arg1);
    if (n < 1) return;

    if (strcmp(cmd, "LIST") == 0) {
        char *s = format_list_tasks();
        if (!s) reply_to_client("cannot list tasks\n", 1);
        else { reply_to_client(s, 0); free(s); }
        return;
    }

    if (strcmp(cmd, "INFO") == 0) {
        if (n < 2) return;
        char *s = format_task_info(arg1);
        if (!s) reply_to_client("cannot read info\n", 1);
        else { reply_to_client(s, 0); free(s); }
        return;
    }

    if (strcmp(cmd, "HIST") == 0) {
        if (n < 2) return;
        char *s = format_task_history(arg1);
        if (!s) reply_to_client("cannot read history\n", 1);
        else { reply_to_client(s, 0); free(s); }
        return;
    }

    reply_to_client("unknown command\n", 1);
}




int main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;
    signal(SIGINT, handle_sigint);

    const char *pipesdir = DEFAULT_PIPESDIR;

    /* Créer le répertoire des pipes si besoin */
    if (mkdir(pipesdir, 0755) < 0 && errno != EEXIST) {
        perror("mkdir pipesdir");
        return 1;
    }

    char req_path[MAX_PATH_LEN];
    char rep_path[MAX_PATH_LEN];
    make_pipe_path(req_path, sizeof(req_path), pipesdir, REQ_PIPE_NAME);
    make_pipe_path(rep_path, sizeof(rep_path), pipesdir, REP_PIPE_NAME);
    strncpy(g_rep_path, rep_path, sizeof(g_rep_path) - 1);
    g_rep_path[sizeof(g_rep_path) - 1] = '\0';

    

    /* Créer les FIFOs si elles n'existent pas */
    if (mkfifo(req_path, 0644) < 0 && errno != EEXIST) {
        perror("mkfifo request");
        return 1;
    }
    if (mkfifo(rep_path, 0644) < 0 && errno != EEXIST) {
        perror("mkfifo reply");
        return 1;
    }

    /* Ouvrir la FIFO de requête en lecture non bloquante */
    int fd_req = open(req_path, O_RDONLY | O_NONBLOCK);
    if (fd_req < 0) {
        perror("open request pipe");
        return 1;
    }

    /* Garder aussi un writer ouvert sur la requête pour éviter EOF */
    int fd_req_w = open(req_path, O_WRONLY | O_NONBLOCK);
    (void)fd_req_w;

    /* Ouvrir la FIFO de réponse en écriture (le démon écrit, le client lit) */
    int fd_rep = open(rep_path, O_WRONLY | O_NONBLOCK);
    if (fd_rep < 0) {
        /* Si aucun client n'a encore ouvert la FIFO en lecture,
           open(O_WRONLY) peut échouer avec ENXIO. On réessaiera plus tard. */
        fd_rep = -1;
    }
    g_fd_rep = fd_rep;



    mkdir(TASKS_DIR, 0755);

    while (!stop) {
        /* Attendre une requête OU le prochain tick de minute */
        time_t now2 = time(NULL);
        struct tm *tm2 = localtime(&now2);
        int timeout_sec = 1;
        if (tm2) {
            timeout_sec = 60 - tm2->tm_sec;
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
            char buf[MAX_MSG];
            ssize_t nread = read(fd_req, buf, sizeof(buf) - 1);

            if (nread < 0) {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
                perror("read request pipe");
                continue;
            }

            if (nread == 0) {
                /* EOF: réouvrir la FIFO request */
                close(fd_req);
                fd_req = open(req_path, O_RDONLY | O_NONBLOCK);
                if (fd_req < 0) {
                    perror("reopen request pipe");
                    stop = 1;
                }
                continue;
            }


            /* nread > 0 : traiter les requêtes */
            buf[nread] = '\0';

            char *save = NULL;
            char *line = strtok_r(buf, "\n", &save);
            while (line) {
                char tmp[MAX_MSG];
                snprintf(tmp, sizeof(tmp), "%s\n", line);
                handle_request_line(tmp);
                line = strtok_r(NULL, "\n", &save);
            }
        }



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
    }
    fprintf(stderr, "erraid: reçu signal de terminaison. Sortie.\n");
    close(fd_req);
    if (fd_req_w >= 0) close(fd_req_w);
    if (fd_rep >= 0) close(fd_rep);

    /* optionnel : tu peux laisser ou enlever les unlink */
    unlink(req_path);
    unlink(rep_path);
    return 0;
    
}
