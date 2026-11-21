/* Inert endpoint for a private mount namespace. Never an optimizer or solver. */
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
extern char **environ;
static void string(const char *text)
{
    putchar('"');
    for (; *text; ++text)
    {
        unsigned char c = (unsigned char)*text;
        if (c == '"' || c == '\\') { putchar('\\'); putchar(c); }
        else if (c < 32) printf("\\u%04x", c);
        else putchar(c);
    }
    putchar('"');
}
int main(int argc, char **argv)
{
    char input[4097]; size_t used = 0; ssize_t n;
    while (used < 4096 && (n = read(0, input + used, 4096 - used)) > 0) used += (size_t)n;
    input[used] = 0;
    int fd = open("/var/lib/one/qualified-probe-calls", O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (fd < 0) return 73;
    if (write(fd, input, used) != (ssize_t)used || write(fd, "\n", 1) != 1) return 74;
    close(fd);
    if (strcmp(input, "EXIT_PARENT") == 0) { kill(getppid(), SIGKILL); return 75; }
    printf("{\"argv\":[");
    for (int i = 0; i < argc; ++i) { if (i) putchar(','); string(argv[i]); }
    printf("],\"environment\":[");
    for (char **e = environ; *e; ++e) { if (e != environ) putchar(','); string(*e); }
    printf("],\"stdin\":"); string(input);
    printf(",\"pid\":%ld,\"parent_pid\":%ld,\"inert_fixture\":true}\n", (long)getpid(), (long)getppid());
    return 0;
}
