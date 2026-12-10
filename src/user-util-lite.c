/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "string-util.h"
#include "user-util-lite.h"

/* One allocation holds the struct followed by the copied field strings, so
 * a single free() releases everything (matches the _malloc API contract). */
static char *pack_strings(char *p, char **fields, size_t n) {
        for (size_t i = 0; i < n; i++) {
                const char *s = fields[i] ?: "";
                size_t len = strlen(s) + 1;
                memcpy(p, s, len);
                fields[i] = p;
                p += len;
        }
        return p;
}

static int scan_passwd(uid_t by_uid, const char *by_name, struct passwd **ret) {
        FILE *f = fopen("/etc/passwd", "re");
        if (!f)
                return -errno;

        char line[4096];
        int r = -ESRCH;
        while (fgets(line, sizeof(line), f)) {
                char *nl = strchr(line, '\n');
                if (nl)
                        *nl = 0;
                /* name:passwd:uid:gid:gecos:home:shell */
                char *save = NULL;
                char *name = strtok_r(line, ":", &save);
                char *pass = strtok_r(NULL, ":", &save);
                char *uid_s = strtok_r(NULL, ":", &save);
                char *gid_s = strtok_r(NULL, ":", &save);
                char *gecos = strtok_r(NULL, ":", &save);
                char *home = strtok_r(NULL, ":", &save);
                char *shell = strtok_r(NULL, ":", &save);
                if (!name || !pass || !uid_s || !gid_s || !gecos || !home || !shell)
                        continue;
                char *end = NULL;
                unsigned long uid = strtoul(uid_s, &end, 10);
                if (end == uid_s || *end)
                        continue;
                unsigned long gid = strtoul(gid_s, &end, 10);
                if (end == gid_s || *end)
                        continue;
                if (by_name ? !streq(name, by_name) : uid != (unsigned long) by_uid)
                        continue;

                char *fields[5] = { name, pass, gecos, home, shell };
                size_t extra = 0;
                for (size_t i = 0; i < 5; i++)
                        extra += strlen(fields[i]) + 1;
                struct passwd *pw = malloc(sizeof(struct passwd) + extra);
                if (!pw) {
                        r = -ENOMEM;
                        break;
                }
                char *p = (char*) pw + sizeof(struct passwd);
                pack_strings(p, fields, 5);
                *pw = (struct passwd) {
                        .pw_name = fields[0],
                        .pw_passwd = fields[1],
                        .pw_uid = (uid_t) uid,
                        .pw_gid = (gid_t) gid,
                        .pw_gecos = fields[2],
                        .pw_dir = fields[3],
                        .pw_shell = fields[4],
                };
                *ret = pw;
                r = 0;
                break;
        }
        fclose(f);
        return r;
}

int lite_getpwnam(const char *name, struct passwd **ret) {
        if (!name || !*name)
                return -EINVAL;
        return scan_passwd(0, name, ret);
}

int lite_getpwuid(uid_t uid, struct passwd **ret) {
        return scan_passwd(uid, NULL, ret);
}

int lite_getgrnam(const char *name, struct group **ret) {
        if (!name || !*name)
                return -EINVAL;
        FILE *f = fopen("/etc/group", "re");
        if (!f)
                return -errno;

        char line[4096];
        int r = -ESRCH;
        while (fgets(line, sizeof(line), f)) {
                char *nl = strchr(line, '\n');
                if (nl)
                        *nl = 0;
                /* name:passwd:gid:members */
                char *save = NULL;
                char *gname = strtok_r(line, ":", &save);
                char *pass = strtok_r(NULL, ":", &save);
                char *gid_s = strtok_r(NULL, ":", &save);
                if (!gname || !pass || !gid_s || !streq(gname, name))
                        continue;
                char *end = NULL;
                unsigned long gid = strtoul(gid_s, &end, 10);
                if (end == gid_s || *end)
                        continue;

                size_t extra = strlen(gname) + 1 + strlen(pass) + 1 + sizeof(char*);
                struct group *gr = malloc(sizeof(struct group) + extra);
                if (!gr) {
                        r = -ENOMEM;
                        break;
                }
                char *p = (char*) gr + sizeof(struct group);
                char *fields[2] = { gname, pass };
                p = pack_strings(p, fields, 2);
                char **mem = (char**) p;
                mem[0] = NULL; /* supplementary member list not needed here */
                *gr = (struct group) {
                        .gr_name = fields[0],
                        .gr_passwd = fields[1],
                        .gr_gid = (gid_t) gid,
                        .gr_mem = mem,
                };
                *ret = gr;
                r = 0;
                break;
        }
        fclose(f);
        return r;
}
