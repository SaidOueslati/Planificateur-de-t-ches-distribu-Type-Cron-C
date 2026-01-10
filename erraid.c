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

/* --- CONSTANTES UTILITAIRES  --- */
#define MAX_MSG 1024
#define MAX_PATH_LEN 2048
#define TYPE_SIMPLE 0x5349
#define TYPE_SEQ 0x5351

/* --- CONSTANTES PROTOCOLE & CONFIGURATION --- */
#define DEFAULT_PIPESDIR "/tmp/erraid/pipes" 
#define DEFAULT_RUNDIR   "/tmp/erraid"
#define REQ_PIPE_NAME    "erraid-request-pipe"
#define REP_PIPE_NAME    "erraid-reply-pipe"

/* OpCodes (Requêtes Client -> Démon) */
#define OP_LIST           0x4c53  /* 'LS' */
#define OP_CREATE         0x4352  /* 'CR' */
#define OP_COMBINE        0x4342  /* 'CB' */
#define OP_REMOVE         0x524d  /* 'RM' */
#define OP_TIMES_EXIT     0x5458  /* 'TX' */
#define OP_STDOUT         0x534f  /* 'SO' */
#define OP_STDERR         0x5345  /* 'SE' */
#define OP_TERM           0x4b49  /* 'TM' */
#define TYPE_SIMPLE       0x5349 /* 'SI' */
#define TYPE_SEQ          0x5351 /* 'SQ' */
#define TYPE_PIPE         0x504c /* 'PL' - Pipeline */
#define TYPE_IF           0x4946 /* 'IF' - Conditionnelle */

/* Réponses (Démon -> Client) */
#define ANS_OK            0x4f4b  /* 'OK' */
#define ANS_ERR           0x4552  /* 'ER' */

/* Erreurs */
#define ERR_NOT_FOUND     0x4e46  /* 'NF' */
#define ERR_NO_RUN        0x4e52  /* 'NR' */

/* --- VARIABLES GLOBALES --- */
/* des variables pour gérer les options -P et -R */
static char g_pipes_dir[MAX_PATH_LEN];
static char g_run_dir[MAX_PATH_LEN];
static char g_tasks_dir[MAX_PATH_LEN];
static char g_rep_path[MAX_PATH_LEN] = {0};  

volatile sig_atomic_t stop = 0;
static int g_fd_rep = -1;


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

/* --- Création récursive de dossiers --- */
static int mkdir_p(const char *path) {
    char tmp[MAX_PATH_LEN];
    char *p = NULL;
    size_t len;

    snprintf(tmp, sizeof(tmp), "%s", path);
    len = strlen(tmp);
    if (tmp[len - 1] == '/')
        tmp[len - 1] = 0;

    for (p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            /* On ignore EEXIST car le dossier peut déjà être là */
            if (mkdir(tmp, 0755) < 0 && errno != EEXIST) return -1;
            *p = '/';
        }
    }
    return (mkdir(tmp, 0755) < 0 && errno != EEXIST) ? -1 : 0;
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
    if (type == TYPE_IF) {
        /* 0: Condition, 1: Then, 2: Else (optionnel) */
        char sub0[MAX_PATH_LEN];
        snprintf(sub0, sizeof(sub0), "%s/0", dir_cmd);
        
        /* On exécute la condition (dossier 0) */
        int ret = run_command_tree(sub0, fd_out, fd_err);
        
        char sub_target[MAX_PATH_LEN];
        if (ret == 0) {
            /* Si succès (0), on prépare le chemin THEN (dossier 1) */
            snprintf(sub_target, sizeof(sub_target), "%s/1", dir_cmd);
        } else {
            /* Sinon, on prépare le chemin ELSE (dossier 2) */
            snprintf(sub_target, sizeof(sub_target), "%s/2", dir_cmd);
        }
        
        struct stat st;
        /* On vérifie si le dossier cible existe (car le ELSE est optionnel) */
        if (stat(sub_target, &st) == 0 && S_ISDIR(st.st_mode)) {
            return run_command_tree(sub_target, fd_out, fd_err);
        }
        return 0; /* Si pas de else à exécuter, on considère que c'est un succès */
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

/* --- Utilitaires suppression et ID --- */

/* Supprime récursivement un dossier (pour OP_REMOVE) */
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

/* Trouve le prochain ID disponible (max + 1) */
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


/* Envoie l'en-tête de réponse (OK ou ER) */
static void envoyer_reponse_simple(int fd, uint16_t type, uint16_t errcode) {
    if (fd < 0) return;
    uint16_t type_be = htobe16(type);
    write_all(fd, &type_be, sizeof(type_be));
    if (type == ANS_ERR) {
        uint16_t err_be = htobe16(errcode);
        write_all(fd, &err_be, sizeof(err_be));
    }
}

/* --- Gestion de CREATE --- */
static void handle_create(int fd_req, int fd_rep) {
    /* Suppression de "Timing t;" qui servait a rien */
    uint64_t min_be; uint32_t hour_be; uint8_t day;
    
    /* 1. Lire Timing */
    if (lire_exact(fd_req, &min_be, 8) != 8 ||
        lire_exact(fd_req, &hour_be, 4) != 4 ||
        lire_exact(fd_req, &day, 1) != 1) {
        envoyer_reponse_simple(fd_rep, ANS_ERR, 0); return;
    }

    /* 2. Lire Arguments */
    uint32_t argc_be;
    if (lire_exact(fd_req, &argc_be, 4) != 4) {
        envoyer_reponse_simple(fd_rep, ANS_ERR, 0); return;
    }
    uint32_t argc = be32toh(argc_be);
    if (argc < 1) { envoyer_reponse_simple(fd_rep, ANS_ERR, 0); return; }

    char **argv = malloc(sizeof(char*) * argc);
    if (!argv) { envoyer_reponse_simple(fd_rep, ANS_ERR, 0); return; }

    for (uint32_t i = 0; i < argc; i++) {
        argv[i] = lire_string(fd_req);
        if (!argv[i]) {
            for (uint32_t j = 0; j < i; j++) free(argv[j]);
            free(argv);
            envoyer_reponse_simple(fd_rep, ANS_ERR, 0);
            return;
        }
    }

    /* 3. Ecriture Disque */
    uint64_t new_id = get_next_id();
    char task_dir[MAX_PATH_LEN];
    snprintf(task_dir, sizeof(task_dir), "%s/%lu", g_tasks_dir, new_id);
    
    if (mkdir(task_dir, 0755) < 0) {
        for (uint32_t i = 0; i < argc; i++) free(argv[i]); 
        free(argv); /* Correction indentation : sur une nouvelle ligne */
        envoyer_reponse_simple(fd_rep, ANS_ERR, 0); return;
    }

    /* Ecriture Timing - UTILISATION DE write_all */
    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/timing", task_dir);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        write_all(fd, &min_be, 8); 
        write_all(fd, &hour_be, 4); 
        write_all(fd, &day, 1);
        close(fd);
    }

    /* Ecriture Cmd */
    snprintf(path, sizeof(path), "%s/cmd", task_dir);
    mkdir(path, 0755);
    
    /* Type (SIMPLE par défaut ici) */
    snprintf(path, sizeof(path), "%s/cmd/type", task_dir);
    fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd >= 0) {
        uint16_t type = htobe16(TYPE_SIMPLE);
        write_all(fd, &type, 2);
        close(fd);
    }

    /* Argv */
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

    /* 4. Réponse OK + ID */
    envoyer_reponse_simple(fd_rep, ANS_OK, 0);
    uint64_t id_be = htobe64(new_id);
    write_all(fd_rep, &id_be, 8);
}

/* --- AJOUT : Gestion de TIMES_EXITCODES (TX) --- */
static void handle_times_exit(int fd_req, int fd_rep) {
    uint64_t id_be;
    if (lire_exact(fd_req, &id_be, 8) != 8) return;
    uint64_t id = be64toh(id_be);

    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/%lu/times-exitcodes", g_tasks_dir, id);
    
    struct stat st;
    if (stat(path, &st) < 0) {
        envoyer_reponse_simple(fd_rep, ANS_ERR, ERR_NOT_FOUND);
        return;
    }

    /* Chaque entrée fait 10 octets (8 pour time + 2 pour code) */
    uint32_t count = st.st_size / 10;
    uint32_t count_be = htobe32(count);

    envoyer_reponse_simple(fd_rep, ANS_OK, 0);
    write_all(fd_rep, &count_be, 4);

    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        char buf[1024];
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            write_all(fd_rep, buf, n);
        }
        close(fd);
    }
}

/* --- AJOUT : Gestion de STDOUT/STDERR (SO/SE) --- */
static void handle_output(int fd_req, int fd_rep, int is_stderr) {
    uint64_t id_be;
    if (lire_exact(fd_req, &id_be, 8) != 8) return;
    uint64_t id = be64toh(id_be);

    char path[MAX_PATH_LEN];
    snprintf(path, sizeof(path), "%s/%lu/%s", g_tasks_dir, id, is_stderr ? "stderr" : "stdout");

    struct stat st;
    if (stat(path, &st) < 0) {
        /* Vérifie si la tâche existe pour renvoyer la bonne erreur */
        char task_dir[MAX_PATH_LEN];
        snprintf(task_dir, sizeof(task_dir), "%s/%lu", g_tasks_dir, id);
        if (access(task_dir, F_OK) < 0) {
             envoyer_reponse_simple(fd_rep, ANS_ERR, ERR_NOT_FOUND);
        } else {
             /* La tâche existe mais pas le fichier -> Jamais lancée */
             envoyer_reponse_simple(fd_rep, ANS_ERR, ERR_NO_RUN);
        }
        return;
    }

    envoyer_reponse_simple(fd_rep, ANS_OK, 0);
    
    uint32_t len = (uint32_t)st.st_size;
    uint32_t len_be = htobe32(len);
    write_all(fd_rep, &len_be, 4);

    int fd = open(path, O_RDONLY);
    if (fd >= 0) {
        char buf[1024];
        ssize_t n;
        while ((n = read(fd, buf, sizeof(buf))) > 0) {
            write_all(fd_rep, buf, n);
        }
        close(fd);
    }
}

/* Envoie récursivement l'arbre de commande (TYPE + DATA) dans le tube */
static void serialize_command_tree(int fd_out, const char *dir_cmd) {
    char type_path[MAX_PATH_LEN];
    snprintf(type_path, sizeof(type_path), "%s/type", dir_cmd);
    
    int fd = open(type_path, O_RDONLY);
    if (fd < 0) return; /* Erreur critique */
    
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
            /* On copie tout le contenu du fichier argv (argc + len + strings) */
            /* Attention: lire_exact pour la taille puis boucle copie */
            struct stat st;
            fstat(fda, &st);
            char *buf = malloc(st.st_size);
            if (buf) {
                lire_exact(fda, buf, st.st_size);
                write_all(fd_out, buf, st.st_size);
                free(buf);
            }
            close(fda);
        }
    } 
    else if (type == TYPE_SEQ || type == TYPE_IF) {
        /* Il faut compter les sous-dossiers valides (0, 1, 2...) */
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

/* Gère OP_LIST : Scanne le dossier tasks et envoie tout */
static void handle_list(int fd_rep) {
    struct dirent **namelist;
    int n = scandir(g_tasks_dir, &namelist, NULL, alphasort);
    if (n < 0) {
        envoyer_reponse_simple(fd_rep, ANS_ERR, 0);
        return;
    }

    /* Compter les tâches valides (ID numérique) */
    uint32_t task_count = 0;
    for (int i = 0; i < n; i++) {
        char *end;
        strtoull(namelist[i]->d_name, &end, 10);
        if (namelist[i]->d_name[0] != '.' && *end == '\0') {
            task_count++;
        }
    }

    envoyer_reponse_simple(fd_rep, ANS_OK, 0);
    uint32_t count_be = htobe32(task_count);
    write_all(fd_rep, &count_be, 4);

    /* Envoi des tâches triées */
    for (int i = 0; i < n; i++) {
        char *end;
        uint64_t id = strtoull(namelist[i]->d_name, &end, 10);
        if (namelist[i]->d_name[0] != '.' && *end == '\0') {
            uint64_t id_be = htobe64(id);
            write_all(fd_rep, &id_be, 8);

            char task_dir[MAX_PATH_LEN];
            snprintf(task_dir, sizeof(task_dir), "%s/%s", g_tasks_dir, namelist[i]->d_name);
            
            /* Envoi Timing */
            char path[MAX_PATH_LEN];
            snprintf(path, sizeof(path), "%s/timing", task_dir);
            int fd = open(path, O_RDONLY);
            if (fd >= 0) {
                char buf[13];
                lire_exact(fd, buf, 13);
                write_all(fd_rep, buf, 13);
                close(fd);
            }

            /* Envoi Cmd Tree */
            snprintf(path, sizeof(path), "%s/cmd", task_dir);
            serialize_command_tree(fd_rep, path);
        }
        free(namelist[i]);
    }
    free(namelist);
}

/* Fonction principale de traitement d'une requête binaire */
static void traiter_requete(int fd_req, int fd_rep) {
    uint16_t opcode_be;
    
    ssize_t n = lire_exact(fd_req, &opcode_be, sizeof(opcode_be));
    if (n != sizeof(opcode_be)) return; 

    uint16_t opcode = be16toh(opcode_be);

    switch (opcode) {
        case OP_TERM:
            envoyer_reponse_simple(fd_rep, ANS_OK, 0);
            stop = 1;
            break;

        case OP_CREATE:
            handle_create(fd_req, fd_rep);
            break;

        case OP_REMOVE:
            {
                uint64_t id_be;
                if (lire_exact(fd_req, &id_be, 8) == 8) {
                    uint64_t id = be64toh(id_be);
                    char path[MAX_PATH_LEN];
                    snprintf(path, sizeof(path), "%s/%lu", g_tasks_dir, id);
                    
                    if (recursive_rm(path) == 0) {
                        envoyer_reponse_simple(fd_rep, ANS_OK, 0);
                    } else {
                        envoyer_reponse_simple(fd_rep, ANS_ERR, ERR_NOT_FOUND);
                    }
                }
            }
            break;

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
    
    /* --- CORRECTION CRITIQUE : FERMETURE DU TUBE --- */
    close(fd_rep);
    g_fd_rep = -1; /* Indique au main qu'il faudra le rouvrir */
}



int main(int argc, char *argv[]) {
    signal(SIGINT, handle_sigint);
    signal(SIGTERM, handle_sigint);

    /* Configuration par défaut initiale */
    strncpy(g_run_dir, DEFAULT_RUNDIR, sizeof(g_run_dir));
    /* On ne définit pas g_pipes_dir tout de suite pour savoir si l'utilisateur l'a changé */
    g_pipes_dir[0] = '\0'; 
    
    int foreground = 1; 
    int opt;

    /* Lecture des arguments */
    while ((opt = getopt(argc, argv, "P:R:Fp:r:")) != -1) {
        switch (opt) {
            case 'P': case 'p': 
                snprintf(g_pipes_dir, sizeof(g_pipes_dir), "%s", optarg); 
                break;
            case 'R': case 'r': 
                snprintf(g_run_dir, sizeof(g_run_dir), "%s", optarg); 
                break;
            case 'F': foreground = 1; break;
            default:
                fprintf(stderr, "Usage: %s [-P pipes_dir] [-R run_dir] [-F]\n", argv[0]);
                return 1;
        }
    }

    /* --- CORRECTION CRUCIALE --- */
    /* Si pipes_dir n'a pas été défini par -p, il devient run_dir/pipes */
    if (g_pipes_dir[0] == '\0') {
        snprintf(g_pipes_dir, sizeof(g_pipes_dir), "%s/pipes", g_run_dir);
    }

    /* Construction du chemin tasks */
    snprintf(g_tasks_dir, sizeof(g_tasks_dir), "%s/tasks", g_run_dir);

    /* --- 2. Création de l'environnement (AVANT le fork) --- */
    
    /* Création des dossiers avec mkdir_p (récursif) pour éviter les erreurs */
    if (mkdir_p(g_run_dir) < 0) { perror("mkdir run_dir"); return 1; }
    if (mkdir_p(g_tasks_dir) < 0) { perror("mkdir tasks_dir"); return 1; }
    if (mkdir_p(g_pipes_dir) < 0) { perror("mkdir pipes_dir"); return 1; }

    char req_path[MAX_PATH_LEN];
    char rep_path[MAX_PATH_LEN];
    make_pipe_path(req_path, sizeof(req_path), g_pipes_dir, REQ_PIPE_NAME);
    make_pipe_path(rep_path, sizeof(rep_path), g_pipes_dir, REP_PIPE_NAME);
    
    /* Sauvegarde pour unlink plus tard */
    strncpy(g_rep_path, rep_path, sizeof(g_rep_path) - 1);
    g_rep_path[sizeof(g_rep_path) - 1] = '\0';

    /* Création des FIFOs */
    if (mkfifo(req_path, 0644) < 0 && errno != EEXIST) {
        perror("mkfifo request"); return 1;
    }
    if (mkfifo(rep_path, 0644) < 0 && errno != EEXIST) {
        perror("mkfifo reply"); return 1;
    }

    /* Ouverture des FIFOs */
    /* 1. On ouvre en NONBLOCK pour ne pas bloquer l'initialisation */
    int fd_req = open(req_path, O_RDONLY | O_NONBLOCK);
    if (fd_req < 0) { perror("open request pipe"); return 1; }

    /* 2. IMPORTANT : On repasse en mode BLOQUANT pour faciliter la lecture */
    /* Cela évite que lire_exact échoue si le client est un peu lent */
    int flags = fcntl(fd_req, F_GETFL);
    fcntl(fd_req, F_SETFL, flags & ~O_NONBLOCK);

    /* On garde un descripteur d'écriture ouvert sur la requête pour éviter EOF infini */
    int fd_req_w = open(req_path, O_WRONLY | O_NONBLOCK);
    (void)fd_req_w;

    /* On tente d'ouvrir le pipe réponse (peut échouer si personne n'écoute, c'est normal) */
    int fd_rep = open(rep_path, O_WRONLY | O_NONBLOCK);
    g_fd_rep = (fd_rep >= 0) ? fd_rep : -1;


    /* --- 3. Daemonisation --- */
    if (!foreground) {
        if (fork() != 0) exit(0);
        setsid(); 
    }

    fprintf(stderr, "[INFO] Erraid demarre. Run: %s\n", g_run_dir);

    /* --- 4. Boucle Principale --- */
    while (!stop) {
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
            if (g_fd_rep < 0) {
                 g_fd_rep = open(rep_path, O_WRONLY | O_NONBLOCK);
            }
            traiter_requete(fd_req, g_fd_rep);
        }

        /* Scan des tâches */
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
                            process_task(entry->d_name);
                        }
                    }
                }
            }
            closedir(d);
        }
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
    }

    fprintf(stderr, "erraid: Arret.\n");
    close(fd_req);
    if (fd_req_w >= 0) close(fd_req_w);
    if (g_fd_rep >= 0) close(g_fd_rep);

    unlink(req_path);
    unlink(rep_path);
    return 0;
}