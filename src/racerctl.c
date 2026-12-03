/* racerctl: control RACERTECH USB screens through racerd (no root needed).
 *   racerctl brightness                 show each screen's brightness
 *   racerctl brightness <0-100>         set every screen
 *   racerctl brightness <port> <0-100>  set one screen (port as listed, e.g. 1-11.1) */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define CONTROL_PATH "/run/racerd/control"

/* Send one command to racerd; prints its reply. Returns 0 on success. */
static int ask(const char *cmd, int show_list)
{
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a = {.sun_family = AF_UNIX};
    snprintf(a.sun_path, sizeof a.sun_path, "%s", CONTROL_PATH);
    if (fd < 0 || connect(fd, (struct sockaddr *)&a, sizeof a)) {
        perror("racerctl: cannot reach racerd at " CONTROL_PATH " (is it running? systemctl status racerd)");
        return 1;
    }
    if (write(fd, cmd, strlen(cmd)) < 0)
        return perror("racerctl"), 1;
    char buf[2048];
    size_t n = 0;
    ssize_t r;
    while (n < sizeof buf - 1 && (r = read(fd, buf + n, sizeof buf - 1 - n)) > 0)
        n += (size_t)r;
    buf[n] = 0;
    close(fd);
    if (!strncmp(buf, "error", 5)) {
        fprintf(stderr, "racerctl: %s", buf + 6);
        return 1;
    }
    if (!show_list)
        return 0;
    int screens = 0;
    for (char *line = strtok(buf, "\n"); line && strcmp(line, "end"); line = strtok(NULL, "\n")) {
        char port[40], conn[40], state[16] = "";
        int b;
        if (sscanf(line, "%39s %d %39s %15s", port, &b, conn, state) < 3)
            continue;
        if (b < 0)
            printf("%-10s %-8s brightness unknown", port, conn);
        else
            printf("%-10s %-8s brightness %3d%%", port, conn, b);
        printf("%s\n", !strcmp(state, "waiting") ? "  (waiting for the desktop to draw it)"
                       : !strcmp(state, "off")   ? "  (off)" : "");
        screens++;
    }
    if (!screens)
        printf("no RACERTECH screens connected\n");
    return 0;
}

static int percent(const char *s)
{
    char *end;
    long v = strtol(s, &end, 10);
    if (*end == '%')
        end++;
    if (*s == 0 || *end || v < 0 || v > 100) {
        fprintf(stderr, "racerctl: brightness must be 0-100, got '%s'\n", s);
        exit(2);
    }
    return (int)v;
}

int main(int argc, char **argv)
{
    char cmd[128];
    if (argc >= 2 && !strcmp(argv[1], "brightness")) {
        if (argc == 2)
            return ask("list\n", 1);
        if (argc == 3) {
            snprintf(cmd, sizeof cmd, "set all %d\n", percent(argv[2]));
            return ask(cmd, 0) || (usleep(150000), ask("list\n", 1)); /* applied between frames */
        }
        if (argc == 4 && strlen(argv[2]) < 40) {
            snprintf(cmd, sizeof cmd, "set %s %d\n", argv[2], percent(argv[3]));
            return ask(cmd, 0) || (usleep(150000), ask("list\n", 1)); /* applied between frames */
        }
    }
    fprintf(stderr, "usage: racerctl brightness                 show each screen's brightness\n"
                    "       racerctl brightness <0-100>         set every screen\n"
                    "       racerctl brightness <port> <0-100>  set one screen (port as listed)\n");
    return 2;
}
