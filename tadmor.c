#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <endian.h>
#include <stdint.h>
#include <getopt.h>
#include <time.h>
#include <ctype.h>

/* --- CONFIGURATION PAR DÉFAUT --- */
#define DEFAULT_PIPESDIR "/tmp/erraid/pipes"
#define REQ_PIPE_NAME    "erraid-request-pipe"
#define REP_PIPE_NAME    "erraid-reply-pipe"
#define MAX_PATH_LEN 512

/* --- OPCODES (Requêtes) --- */
#define OP_LIST           0x4c53  /* 'LS' */
#define OP_CREATE         0x4352  /* 'CR' */
#define OP_COMBINE        0x4342  /* 'CB' */
#define OP_REMOVE         0x524d  /* 'RM' */
#define OP_TIMES_EXIT     0x5458  /* 'TX' */
#define OP_STDOUT         0x534f  /* 'SO' */
#define OP_STDERR         0x5345  /* 'SE' */
#define OP_TERM           0x4b49  /* 'KI' */

/* --- TYPES DE TÂCHES / COMBINAISONS --- */
#define TYPE_SIMPLE       0x5349
#define TYPE_SEQ          0x5351
#define TYPE_PIPE         0x504c
#define TYPE_IF           0x4946

/* --- RÉPONSES --- */
#define ANS_OK            0x4f4b
#define ANS_ERR           0x4552

/* --- GLOBALES --- */
static char g_pipes_dir[MAX_PATH_LEN];

typedef struct {
    uint64_t minutes;
    uint32_t hours;
    uint8_t days;
} Timing;

/* --- UTILITAIRES E/S --- */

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
        total += r;
    }
    return total;
}

static ssize_t ecrire_exact(int fd, const void *buf, size_t n) {
    size_t total = 0;
    const char *p = (const char *)buf;
    while (total < n) {
        ssize_t w = write(fd, p + total, n - total);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        total += w;
    }
    return total;
}

static char *lire_string(int fd) {
    uint32_t len_be;
    if (lire_exact(fd, &len_be, 4) != 4) return NULL;
    uint32_t len = be32toh(len_be);
    char *s = malloc(len + 1);
    if (!s) return NULL;
    if (lire_exact(fd, s, len) != (ssize_t)len) { free(s); return NULL; }
    s[len] = '\0';
    return s;
}

static void make_pipe_path(char *dst, size_t dstsz, const char *name) {
    snprintf(dst, dstsz, "%s/%s", g_pipes_dir, name);
}

/* --- GESTION DU TIMING --- */

/* Initialise un timing à "tout le temps" (*) */
static void init_timing_all(Timing *t) {
    t->minutes = 0xFFFFFFFFFFFFFFFULL; /* 60 bits à 1 */
    t->hours   = 0xFFFFFF;             /* 24 bits à 1 */
    t->days    = 0x7F;                 /* 7 bits à 1 */
}

/* Initialise un timing à "jamais" (- - -) pour les tâches abstraites (-n) */
static void init_timing_none(Timing *t) {
    t->minutes = 0;
    t->hours   = 0;
    t->days    = 0;
}

/* Parse une chaîne de type "1,2,5-7" et remplit le masque de bits */
static uint64_t parse_list(const char *arg, int max_val) {
    uint64_t mask = 0;
    char *str = strdup(arg);
    char *token = strtok(str, ",");
    while (token) {
        char *dash = strchr(token, '-');
        if (dash) {
            *dash = '\0';
            int start = atoi(token);
            int end = atoi(dash + 1);
            for (int i = start; i <= end && i <= max_val; i++) mask |= (1ULL << i);
        } else {
            int val = atoi(token);
            if (val <= max_val) mask |= (1ULL << val);
        }
        token = strtok(NULL, ",");
    }
    free(str);
    return mask;
}

/* --- AFFICHAGE --- */

static void print_timing_field(uint64_t bits, int max_val) {
    int all = 1;
    for(int i=0; i<=max_val; i++) {
        if (! (bits & (1ULL << i))) { all = 0; break; }
    }
    if (all) { printf("*"); return; }
    if (bits == 0) { printf("-"); return; }
    
    int first = 1;
    int i = 0;
    while (i <= max_val) {
        if (bits & (1ULL << i)) {
            if (!first) printf(",");
            int start = i;
            while (i < max_val && (bits & (1ULL << (i+1)))) {
                i++;
            }
            int end = i;
            if (start == end) printf("%d", start);
            else printf("%d-%d", start, end);
            first = 0;
        }
        i++;
    }
}

static void print_timing(int fd) {
    uint64_t min_be; uint32_t hour_be; uint8_t day;
    lire_exact(fd, &min_be, 8);
    lire_exact(fd, &hour_be, 4);
    lire_exact(fd, &day, 1);

    print_timing_field(be64toh(min_be), 59); printf(" ");
    print_timing_field(be32toh(hour_be), 23); printf(" ");
    print_timing_field(day, 6); 
}

static void print_command(int fd) {
    uint16_t type_be;
    lire_exact(fd, &type_be, 2);
    uint16_t type = be16toh(type_be);

    if (type == TYPE_SIMPLE) {
        uint32_t argc_be;
        lire_exact(fd, &argc_be, 4);
        uint32_t argc = be32toh(argc_be);
        for(uint32_t i=0; i<argc; i++) {
            char *arg = lire_string(fd);
            if(i > 0) printf(" ");
            printf("%s", arg);
            free(arg);
        }
    } else if (type == TYPE_SEQ || type == TYPE_IF || type == TYPE_PIPE) {
        uint32_t nb_be;
        lire_exact(fd, &nb_be, 4);
        uint32_t n = be32toh(nb_be);
        
        if (type == TYPE_IF) printf("if "); else printf("(");

        for(uint32_t i=0; i<n; i++) {
            if (type == TYPE_SEQ && i > 0) printf("; ");
            if (type == TYPE_PIPE && i > 0) printf("| ");
            if (type == TYPE_IF && i == 1) printf(" then ");
            if (type == TYPE_IF && i == 2) printf(" else ");
            print_command(fd);
        }

        if (type == TYPE_IF) printf(" fi"); else printf(")");
    }
}

static void print_times_exit(int fd) {
    uint32_t count_be;
    if (lire_exact(fd, &count_be, 4) != 4) return;
    uint32_t count = be32toh(count_be);
    
    for (uint32_t i = 0; i < count; i++) {
        int64_t t_be; uint16_t c_be;
        lire_exact(fd, &t_be, 8);
        lire_exact(fd, &c_be, 2);
        
        time_t t = (time_t)be64toh(t_be);
        uint16_t c = be16toh(c_be);
        
        char buf[64];
        struct tm *tm = localtime(&t);
        strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", tm);
        printf("%s %d\n", buf, c);
    }
}

static void print_raw_output(int fd) {
    uint32_t len_be;
    if (lire_exact(fd, &len_be, 4) != 4) return;
    uint32_t len = be32toh(len_be);
    
    char buf[4096];
    size_t total_read = 0;
    while (total_read < len) {
        size_t to_read = sizeof(buf);
        if (len - total_read < to_read) to_read = len - total_read;
        ssize_t r = read(fd, buf, to_read);
        if (r <= 0) break;
        ecrire_exact(STDOUT_FILENO, buf, r);
        total_read += r;
    }
}

/* --- ENVOI DES REQUÊTES --- */

static int envoyer_creation(int fd_req, Timing *t, int argc, char **argv) {
    uint64_t min_be = htobe64(t->minutes);
    uint32_t hour_be = htobe32(t->hours);
    uint8_t day = t->days;

    ecrire_exact(fd_req, &min_be, 8);
    ecrire_exact(fd_req, &hour_be, 4);
    ecrire_exact(fd_req, &day, 1);

    uint32_t argc_be = htobe32(argc);
    ecrire_exact(fd_req, &argc_be, 4);

    for(int i=0; i<argc; i++) {
        uint32_t len = strlen(argv[i]);
        uint32_t len_be = htobe32(len);
        ecrire_exact(fd_req, &len_be, 4);
        ecrire_exact(fd_req, argv[i], len);
    }
    return 0;
}

static int envoyer_combine(int fd_req, uint16_t type, Timing *t, int count, char **ids) {
    uint16_t type_be = htobe16(type);
    ecrire_exact(fd_req, &type_be, 2);

    uint64_t min_be = htobe64(t->minutes);
    uint32_t hour_be = htobe32(t->hours);
    uint8_t day = t->days;
    ecrire_exact(fd_req, &min_be, 8);
    ecrire_exact(fd_req, &hour_be, 4);
    ecrire_exact(fd_req, &day, 1);

    uint32_t count_be = htobe32(count);
    ecrire_exact(fd_req, &count_be, 4);

    for(int i=0; i<count; i++) {
        uint64_t id = strtoull(ids[i], NULL, 10);
        uint64_t id_be = htobe64(id);
        ecrire_exact(fd_req, &id_be, 8);
    }
    return 0;
}

/* --- MAIN --- */

int main(int argc, char *argv[]) {
    strncpy(g_pipes_dir, DEFAULT_PIPESDIR, sizeof(g_pipes_dir));
    
    int opt;
    int mode = 0; 
    /* MODES: 1=LIST, 2=TERM, 3=CREATE, 4=SEQ, 5=PIPE, 6=IF, 7=REMOVE, 8=EXIT, 9=STDOUT, 10=STDERR */
    
    uint64_t arg_id = 0;
    Timing timing;
    init_timing_all(&timing);
    int is_abstract = 0;
    
    /* MODIFICATION ICI: Chaine getopt nettoyée pour 'p' (sans :) et gestion correcte de 'P' */
    while ((opt = getopt(argc, argv, "P:plqcsirnm:H:d:x:o:e:")) != -1) {
        switch (opt) {
            case 'P': strncpy(g_pipes_dir, optarg, sizeof(g_pipes_dir)); break;
            case 'l': mode = 1; break;
            case 'q': mode = 2; break;
            case 'c': mode = 3; break;
            case 's': mode = 4; break;
            case 'p': mode = 5; break; /* -p pour pipeline, pas d'argument ici */
            case 'i': mode = 6; break;
            case 'r': mode = 7; break;
            case 'x': mode = 8; arg_id = strtoull(optarg, NULL, 10); break;
            case 'o': mode = 9; arg_id = strtoull(optarg, NULL, 10); break;
            case 'e': mode = 10; arg_id = strtoull(optarg, NULL, 10); break;
            case 'n': is_abstract = 1; break;
            case 'm': timing.minutes = parse_list(optarg, 59); break;
            case 'H': timing.hours = parse_list(optarg, 23); break;
            case 'd': timing.days = parse_list(optarg, 6); break;
        }
    }

    if (mode == 0) {
        fprintf(stderr, "Usage: %s -[l|q|c|s|p|i|r|x|o|e] ...\n", argv[0]);
        return 1;
    }

    if (is_abstract) init_timing_none(&timing);

    /* Ouverture du pipe REQ */
    char req_path[MAX_PATH_LEN], rep_path[MAX_PATH_LEN];
    make_pipe_path(req_path, sizeof(req_path), REQ_PIPE_NAME);
    make_pipe_path(rep_path, sizeof(rep_path), REP_PIPE_NAME);

    int fd_req = open(req_path, O_WRONLY);
    if (fd_req < 0) { perror("open req"); return 1; }

    /* Envoi Opcode */
    uint16_t opcode = 0;
    if (mode == 1) opcode = OP_LIST;
    else if (mode == 2) opcode = OP_TERM;
    else if (mode == 3) opcode = OP_CREATE;
    else if (mode >= 4 && mode <= 6) opcode = OP_COMBINE;
    else if (mode == 7) opcode = OP_REMOVE;
    else if (mode == 8) opcode = OP_TIMES_EXIT;
    else if (mode == 9) opcode = OP_STDOUT;
    else if (mode == 10) opcode = OP_STDERR;

    uint16_t op_be = htobe16(opcode);
    ecrire_exact(fd_req, &op_be, 2);

    /* Envoi Arguments spécifiques */
    if (mode == 3) { /* CREATE */
        /* Les arguments restants sont la commande */
        int cmd_argc = argc - optind;
        if (cmd_argc < 1) { fprintf(stderr, "Erreur: Commande manquante\n"); close(fd_req); return 1; }
        envoyer_creation(fd_req, &timing, cmd_argc, &argv[optind]);
    } 
    else if (mode >= 4 && mode <= 6) { /* COMBINE (SEQ/PIPE/IF) */
        int ids_count = argc - optind;
        if (mode == 6 && ids_count < 2) { fprintf(stderr, "Erreur: IF nécessite 2 ou 3 IDs\n"); close(fd_req); return 1; }
        if (ids_count < 2 && mode != 6) { fprintf(stderr, "Erreur: Combine nécessite au moins 2 IDs\n"); close(fd_req); return 1; }
        
        uint16_t type = (mode == 4) ? TYPE_SEQ : (mode == 5) ? TYPE_PIPE : TYPE_IF;
        envoyer_combine(fd_req, type, &timing, ids_count, &argv[optind]);
    }
    else if (mode == 7) { /* REMOVE */
        if (optind >= argc) { fprintf(stderr, "Erreur: ID manquant pour -r\n"); close(fd_req); return 1; }
        uint64_t id = strtoull(argv[optind], NULL, 10);
        uint64_t id_be = htobe64(id);
        ecrire_exact(fd_req, &id_be, 8);
    }
    else if (mode >= 8) { /* INFO (X/O/E) */
        uint64_t id_be = htobe64(arg_id);
        ecrire_exact(fd_req, &id_be, 8);
    }

    close(fd_req);

    /* Lecture Réponse */
    int fd_rep = open(rep_path, O_RDONLY);
    if (fd_rep < 0) { perror("open rep"); return 1; }

    uint16_t anstype_be;
    if (lire_exact(fd_rep, &anstype_be, 2) != 2) { close(fd_rep); return 1; }

    int ret = 0;
    if (be16toh(anstype_be) == ANS_OK) {
        if (mode == 1) { /* LIST */
            uint32_t nb_be;
            lire_exact(fd_rep, &nb_be, 4);
            uint32_t nb = be32toh(nb_be);
            for(uint32_t i=0; i<nb; i++) {
                uint64_t id_be;
                lire_exact(fd_rep, &id_be, 8);
                printf("%lu: ", be64toh(id_be));
                print_timing(fd_rep);
                printf(" ");
                print_command(fd_rep);
                printf("\n");
            }
        }
        else if (mode == 3 || (mode >= 4 && mode <= 6)) { /* CREATE / COMBINE -> Affiche ID */
            uint64_t id_be;
            lire_exact(fd_rep, &id_be, 8);
            printf("%lu\n", be64toh(id_be));
        }
        else if (mode == 8) print_times_exit(fd_rep);
        else if (mode == 9 || mode == 10) print_raw_output(fd_rep);
    } else {
        uint16_t err_be;
        lire_exact(fd_rep, &err_be, 2);
        /* fprintf(stderr, "Erreur serveur: %d\n", be16toh(err_be)); */
        ret = 1;
    }

    close(fd_rep);
    return ret;
}