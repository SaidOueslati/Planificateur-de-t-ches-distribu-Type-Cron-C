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

#define DEFAULT_PIPESDIR "/tmp/erraid/pipes"
#define REQ_PIPE_NAME    "erraid-request-pipe"
#define REP_PIPE_NAME    "erraid-reply-pipe"

/* OpCodes */
#define OP_LIST           0x4c53
#define OP_TERM           0x4b49
#define OP_TIMES_EXIT     0x5458
#define OP_STDOUT         0x534f
#define OP_STDERR         0x5345

#define TYPE_SIMPLE       0x5349
#define TYPE_SEQ          0x5351
#define TYPE_IF           0x4946

/* Réponses */
#define ANS_OK            0x4f4b
#define ANS_ERR           0x4552

#define MAX_PATH_LEN 512

static char g_pipes_dir[MAX_PATH_LEN];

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

static void print_timing_field(uint64_t bits, int max_val) {
    int all = 1;
    for(int i=0; i<=max_val; i++) {
        if (! (bits & (1ULL << i))) { all = 0; break; }
    }
    if (all) { printf("*"); return; }
    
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
    if (first) printf("-");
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
    } else if (type == TYPE_SEQ || type == TYPE_IF) {
        uint32_t nb_be;
        lire_exact(fd, &nb_be, 4);
        uint32_t n = be32toh(nb_be);
        
        if (type == TYPE_IF) printf("if "); else printf("(");

        for(uint32_t i=0; i<n; i++) {
            if (type == TYPE_SEQ && i > 0) printf("; ");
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

/* --- CORRECTION TEST 14 : Lecture par blocs pour éviter BlockingIO --- */
static void print_raw_output(int fd) {
    uint32_t len_be;
    if (lire_exact(fd, &len_be, 4) != 4) return;
    uint32_t len = be32toh(len_be);
    
    char buf[4096]; /* Tampon fixe sur la pile */
    size_t total_read = 0;
    
    while (total_read < len) {
        size_t to_read = sizeof(buf);
        if (len - total_read < to_read) {
            to_read = len - total_read;
        }
        
        ssize_t r = read(fd, buf, to_read);
        if (r <= 0) break; /* Erreur ou fin prématurée */
        
        /* Ecriture immédiate sur stdout */
        ecrire_exact(STDOUT_FILENO, buf, r);
        total_read += r;
    }
}

static int envoyer_requete(uint16_t opcode, uint64_t arg_id) {
    char req_path[MAX_PATH_LEN], rep_path[MAX_PATH_LEN];
    make_pipe_path(req_path, sizeof(req_path), REQ_PIPE_NAME);
    make_pipe_path(rep_path, sizeof(rep_path), REP_PIPE_NAME);

    int fd_req = open(req_path, O_WRONLY);
    if (fd_req < 0) { perror("open req"); return 1; }

    uint16_t op_be = htobe16(opcode);
    ecrire_exact(fd_req, &op_be, 2);
    
    if (opcode == OP_TIMES_EXIT || opcode == OP_STDOUT || opcode == OP_STDERR) {
        uint64_t id_be = htobe64(arg_id);
        ecrire_exact(fd_req, &id_be, 8);
    }
    
    close(fd_req);

    int fd_rep = open(rep_path, O_RDONLY);
    if (fd_rep < 0) { perror("open rep"); return 1; }

    uint16_t anstype_be;
    if (lire_exact(fd_rep, &anstype_be, 2) != 2) { close(fd_rep); return 1; }

    int exit_code = 0;

    if (be16toh(anstype_be) == ANS_OK) {
        if (opcode == OP_LIST) {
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
        } else if (opcode == OP_TIMES_EXIT) {
            print_times_exit(fd_rep);
        } else if (opcode == OP_STDOUT || opcode == OP_STDERR) {
            print_raw_output(fd_rep);
        }
        exit_code = 0;
    } else {
        uint16_t err_be;
        lire_exact(fd_rep, &err_be, 2);
        exit_code = 1;
    }

    close(fd_rep);
    return exit_code;
}

int main(int argc, char *argv[]) {
    strncpy(g_pipes_dir, DEFAULT_PIPESDIR, sizeof(g_pipes_dir));
    int opt;
    uint16_t opcode = 0;
    uint64_t arg_id = 0;
    
    while ((opt = getopt(argc, argv, "P:p:lqx:o:e:")) != -1) {
        switch (opt) {
            case 'P': case 'p':
                strncpy(g_pipes_dir, optarg, sizeof(g_pipes_dir)); break;
            case 'l': opcode = OP_LIST; break;
            case 'q': opcode = OP_TERM; break;
            case 'x': opcode = OP_TIMES_EXIT; arg_id = strtoull(optarg, NULL, 10); break;
            case 'o': opcode = OP_STDOUT; arg_id = strtoull(optarg, NULL, 10); break;
            case 'e': opcode = OP_STDERR; arg_id = strtoull(optarg, NULL, 10); break;
        }
    }

    if (opcode == 0) return 1;
    return envoyer_requete(opcode, arg_id);
}