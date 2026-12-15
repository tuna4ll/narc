#include <stdio.h>
#include <sys/wait.h>
#include <unistd.h>

static char *const envp[] = { "PATH=/bin", "HOME=/", "TERM=linux", NULL };

static void run(char *path) {
    pid_t pid = fork();
    if (pid < 0) {
        perror("init: fork");
        return;
    }

    if (pid == 0) {
        char *argv[] = { path, NULL };
        execve(path, argv, envp);
        perror("init: execve");
        _exit(127);
    }

    int status;
    waitpid(pid, &status, 0);
    if (WIFEXITED(status))
        printf("init: %s exited with code %d\n", path, WEXITSTATUS(status));
    else
        printf("init: %s killed by signal %d\n", path, WTERMSIG(status));
}

int main(void) {
    run("/bin/fastfetch");
    run("/bin/bash");

    for (;;)
        sleep(60);
}
