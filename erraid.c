
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <signal.h>

#define TASKS_DIR "./tasks"
#define LOGS_DIR "./logs"
#define CMD_FILE "cmd"
#define SCHEDULE_FILE "schedule"
volatile sig_atomic_t stop = 0;

typedef struct {
    char id[32];
    char cmd[256];
    int minutes[60];  // 1 si la tâche doit s'exécuter à cette minute
    int hours[24];    // idem pour les heures
    int days[7];      // 0 = dimanche, 6 = samedi
} Task;

/* Handler pour terminer proprement */
void handle_sigint(int sig) {
    (void)sig;
    stop = 1;
}

/* Fonction pour exécuter une commande et enregistrer les logs */
void execute_task(Task *task) {

    char log_dir[256];
    snprintf(log_dir, sizeof(log_dir), "%s/%s", LOGS_DIR, task->id);
    mkdir(log_dir, 0755);

    char out_file[256], err_file[256], status_file[256];
    snprintf(out_file, sizeof(out_file), "%s/stdout", log_dir);
    snprintf(err_file, sizeof(err_file), "%s/stderr", log_dir);
    snprintf(status_file, sizeof(status_file), "%s/status", log_dir);
    // Effacer les fichiers de logs avant chaque exécution de tâche
    truncate(out_file, 0);
    truncate(err_file, 0);
    truncate(status_file, 0);

   pid_t pid = fork();
if (pid == 0) {
    // Processus fils
    int fd_out = open(out_file, O_WRONLY | O_CREAT | O_APPEND, 0644);
    int fd_err = open(err_file, O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd_out < 0 || fd_err < 0) { perror("open"); exit(1); }
    dup2(fd_out, STDOUT_FILENO);
    dup2(fd_err, STDERR_FILENO);
    close(fd_out);
    close(fd_err);

    execl("/bin/sh", "sh", "-c", task->cmd, NULL);
    perror("execl");
    exit(1);
} else if (pid > 0) {
    int status;
    waitpid(pid, &status, 0);
    FILE *f = fopen(status_file, "a");
    if (f) {
        fprintf(f, "%s %d\n", WEXITSTATUS(status));
        fclose(f);
    }
} else {
    perror("fork");
}

}

/* Lecture du fichier schedule */
void parse_schedule(Task *task, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) {
        perror("open schedule");
        // On désactive la tâche si le schedule est absent
        memset(task->minutes, 0, sizeof(task->minutes));
        memset(task->hours, 0, sizeof(task->hours));
        memset(task->days, 0, sizeof(task->days));
        return;
    }
    int minute, hour, day;
    // Ex: "5 10 *" => minute=5, hour=10, day=all
    while (fscanf(f, "%d %d %d", &minute, &hour, &day) == 3) {
        if (minute >= 0 && minute < 60) task->minutes[minute] = 1;
        if (hour >= 0 && hour < 24) task->hours[hour] = 1;
        if (day == -1) { // Convention: -1 = joker (*)
            for (int i = 0; i < 7; i++) task->days[i] = 1;
        } else if (day >= 0 && day < 7) {
            task->days[day] = 1;
        }
    }
    fclose(f);
}

/* Chargement des tâches depuis ./tasks */
int load_tasks(Task tasks[], int max_tasks) {
    DIR *dir = opendir(TASKS_DIR);
    if (!dir) {
        perror("opendir tasks");
        return 0;
    }

    struct dirent *entry;
    int count = 0;
    while ((entry = readdir(dir)) != NULL && count < max_tasks) {
        if (entry->d_name[0] == '.') continue;

        Task *t = &tasks[count];
        strncpy(t->id, entry->d_name, sizeof(t->id));

        char cmd_path[256], sched_path[256];
        snprintf(cmd_path, sizeof(cmd_path), "%s/%s/%s", TASKS_DIR, entry->d_name, CMD_FILE);
        snprintf(sched_path, sizeof(sched_path), "%s/%s/%s", TASKS_DIR, entry->d_name, SCHEDULE_FILE);

        FILE *f = fopen(cmd_path, "r");
        if (f) {
            fgets(t->cmd, sizeof(t->cmd), f);
            t->cmd[strcspn(t->cmd, "\n")] = '\0';
            fclose(f);
        } else {
            strcpy(t->cmd, "echo missing command");
        }

        parse_schedule(t, sched_path);
        count++;
    }

    closedir(dir);
    printf("Loaded %d tasks\n", count);
    return count;
}

/* Vérifie si une tâche doit être exécutée maintenant */
int should_run(Task *task, struct tm *tm_now) {
    return task->minutes[tm_now->tm_min] &&
           task->hours[tm_now->tm_hour] &&
           task->days[tm_now->tm_wday];
}

/* Boucle principale */
int main() {
    signal(SIGINT, handle_sigint);
    mkdir(LOGS_DIR, 0755);

    Task tasks[64];
    int nb = load_tasks(tasks, 64);

    while (!stop) {
        time_t now = time(NULL);
        struct tm *tm_now = localtime(&now);

        for (int i = 0; i < nb; i++) {
            if (should_run(&tasks[i], tm_now)) {
                execute_task(&tasks[i]);
            }
        }

        sleep(60 - tm_now->tm_sec); // Attendre la minute suivante
    }

    printf("erraid stopped cleanly.\n");
    return 0;
}
