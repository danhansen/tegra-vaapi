// Run FFmpeg in its normal container. Use -stats_mux_pre pipe:1 and
// -stats_mux_pre_fmt 'MUXPOINT {n}' so each output packet flushes a record.
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int64_t monotonic_ns(void)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
        perror("clock_gettime");
        exit(1);
    }
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

int main(int argc, char **argv)
{
    const int timestamps = argc > 1 && strcmp(argv[1], "--timestamps") == 0;
    const int program = timestamps ? 2 : 1;
    int output[2];
    if (argc <= program || pipe(output) < 0)
        return 1;
    const int64_t start = monotonic_ns();
    pid_t child = fork();
    if (child < 0)
        return 1;
    if (child == 0) {
        close(output[0]);
        if (dup2(output[1], STDOUT_FILENO) < 0)
            _exit(126);
        close(output[1]);
        execv(argv[program], &argv[program]);
        perror("execv");
        _exit(127);
    }

    close(output[1]);
    FILE *stream = fdopen(output[0], "r");
    if (!stream)
        return 1;
    char line[256];
    unsigned packets = 0;
    int64_t first = 0, last = 0;
    while (fgets(line, sizeof(line), stream)) {
        if (strncmp(line, "MUXPOINT ", 9) == 0) {
            last = monotonic_ns();
            if (timestamps)
                printf("STAMP %u %" PRId64 "\n", packets, last);
            if (!packets++)
                first = last;
        } else {
            fputs(line, stdout);
        }
    }
    int read_failed = ferror(stream);
    fclose(stream);
    int status;
    while (waitpid(child, &status, 0) < 0) {
        if (errno != EINTR)
            return 1;
    }
    const int64_t end = monotonic_ns();
    if (read_failed || !WIFEXITED(status) || WEXITSTATUS(status) || !packets)
        return 1;
    printf("PACKETS %u %" PRId64 " %" PRId64 " %" PRId64 " %" PRId64 "\n",
           packets, start, first, last, end);
    return 0;
}
