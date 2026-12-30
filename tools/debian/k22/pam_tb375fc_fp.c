/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Minimal PAM authentication module for TB375FC Goodix fingerprint (fpd socket).
 * Always falls back cleanly to password auth if socket is missing, busy, blocked,
 * or times out after 15 seconds. */
#define _GNU_SOURCE
#include <errno.h>
#include <poll.h>
#include <security/pam_appl.h>
#include <security/pam_modules.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define FP_SOCKET "/run/tb375fc-fp/socket"
#define FP_TIMEOUT_MS 15000

PAM_EXTERN int pam_sm_setcred(pam_handle_t *pamh, int flags, int argc, const char **argv) {
    (void)pamh; (void)flags; (void)argc; (void)argv;
    return PAM_SUCCESS;
}

PAM_EXTERN int pam_sm_authenticate(pam_handle_t *pamh, int flags, int argc, const char **argv) {
    const char *user = NULL;
    int fd, rc, ret = PAM_AUTHINFO_UNAVAIL;
    struct sockaddr_un addr;
    char req[256], buf[512];
    size_t used = 0;

    (void)flags; (void)argc; (void)argv;

    if (pam_get_user(pamh, &user, NULL) != PAM_SUCCESS || !user || !user[0])
        return PAM_USER_UNKNOWN;

    for (const char *p = user; *p; p++) {
        if ((unsigned char)*p <= 0x20 || (unsigned char)*p >= 0x7f)
            return PAM_AUTHINFO_UNAVAIL;
    }

    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
        return PAM_AUTHINFO_UNAVAIL;

    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    strncpy(addr.sun_path, FP_SOCKET, sizeof(addr.sun_path) - 1);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return PAM_AUTHINFO_UNAVAIL;
    }

    rc = snprintf(req, sizeof(req), "verify %s\n", user);
    if (rc <= 0 || (size_t)rc >= sizeof(req) || write(fd, req, (size_t)rc) != rc) {
        close(fd);
        return PAM_AUTHINFO_UNAVAIL;
    }

    for (;;) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, FP_TIMEOUT_MS);
        if (pr <= 0) {
            ret = PAM_AUTHINFO_UNAVAIL;
            break;
        }
        if (used >= sizeof(buf) - 1) {
            ret = PAM_AUTH_ERR;
            break;
        }
        ssize_t n = read(fd, buf + used, sizeof(buf) - 1 - used);
        if (n <= 0) {
            ret = PAM_AUTHINFO_UNAVAIL;
            break;
        }
        used += (size_t)n;
        buf[used] = '\0';

        char *line = buf, *nl;
        int done = 0;
        while ((nl = strchr(line, '\n')) != NULL) {
            *nl = '\0';
            if (strcmp(line, "match") == 0) {
                ret = PAM_SUCCESS;
                done = 1;
                break;
            }
            if (strcmp(line, "nomatch") == 0) {
                ret = PAM_AUTH_ERR;
                done = 1;
                break;
            }
            if (strcmp(line, "blocked") == 0 || strcmp(line, "busy") == 0 ||
                strncmp(line, "error", 5) == 0 || strcmp(line, "none") == 0) {
                ret = PAM_AUTHINFO_UNAVAIL;
                done = 1;
                break;
            }
            line = nl + 1;
        }
        if (done)
            break;
        if (line != buf) {
            size_t rem = strlen(line);
            memmove(buf, line, rem + 1);
            used = rem;
        }
    }

    close(fd);
    return ret;
}
