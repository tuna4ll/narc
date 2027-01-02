#include <stdio.h>
#include <sys/ioctl.h>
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
        // job control needs a session that owns the console
        setsid();
        ioctl(0, TIOCSCTTY, 0);
        char *argv[] = { path, NULL };
        execve(path, argv, envp);
        perror("init: execve");
        _exit(127);
    }

    // orphans end up here too
    int status;
    while (waitpid(-1, &status, 0) != pid)
        ;
    if (WIFEXITED(status))
        printf("init: %s exited with code %d\n", path, WEXITSTATUS(status));
    else
        printf("init: %s killed by signal %d\n", path, WTERMSIG(status));
}

int main(void) {
    run("/bin/fastfetch");
    run("/bin/bash");

    for (;;)
        if (wait(NULL) < 0)
            sleep(60);
}
