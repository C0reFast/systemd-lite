/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "alloc-util.h"
#include "fd-util.h"
#include "string-util.h"
#include "user-util-lite.h"
#include "user-util.h"

/* Account files store these fields in decimal and may pad them with zeros. */
static const char* skip_id_padding(const char *field) {
        while (field[0] == '0' && field[1] >= '0' && field[1] <= '9')
                field++;
        return field;
}

/* One allocation holds the struct followed by the copied field strings, so
 * a single free() releases everything (matches the _malloc API contract). */
static void pack_strings(char *p, char **fields, size_t n) {
        for (size_t i = 0; i < n; i++) {
                const char *s = fields[i] ?: "";
                size_t len = strlen(s) + 1;
                memcpy(p, s, len);
                fields[i] = p;
                p += len;
        }
}

static int scan_passwd(uid_t by_uid, const char *by_name, struct passwd **ret) {
        _cleanup_fclose_ FILE *f = fopen("/etc/passwd", "re");
        if (!f)
                return -errno;

        _cleanup_free_ char *line = NULL;
        size_t capacity = 0;
        int r = -ESRCH;
        while (getline(&line, &capacity, f) >= 0) {
                char *nl = strchr(line, '\n');
                if (nl)
                        *nl = 0;
                /* name:passwd:uid:gid:gecos:home:shell */
                char *rest = line;
                char *name = strsep(&rest, ":");
                char *pass = strsep(&rest, ":");
                char *uid_s = strsep(&rest, ":");
                char *gid_s = strsep(&rest, ":");
                char *gecos = strsep(&rest, ":");
                char *home = strsep(&rest, ":");
                char *shell = strsep(&rest, ":");
                if (!name || !pass || !uid_s || !gid_s || !gecos || !home || !shell)
                        continue;
                uid_t uid;
                gid_t gid;
                if (parse_uid(skip_id_padding(uid_s), &uid) < 0 ||
                    parse_gid(skip_id_padding(gid_s), &gid) < 0)
                        continue;
                if (by_name ? !streq(name, by_name) : uid != by_uid)
                        continue;

                char *fields[5] = { name, pass, gecos, home, shell };
                size_t extra = 0;
                for (size_t i = 0; i < ELEMENTSOF(fields); i++)
                        extra += strlen(fields[i]) + 1;
                struct passwd *pw = malloc(sizeof(struct passwd) + extra);
                if (!pw) {
                        r = -ENOMEM;
                        break;
                }
                char *p = (char*) pw + sizeof(struct passwd);
                pack_strings(p, fields, ELEMENTSOF(fields));
                *pw = (struct passwd) {
                        .pw_name = fields[0],
                        .pw_passwd = fields[1],
                        .pw_uid = uid,
                        .pw_gid = gid,
                        .pw_gecos = fields[2],
                        .pw_dir = fields[3],
                        .pw_shell = fields[4],
                };
                *ret = pw;
                r = 0;
                break;
        }
        return r;
}

int lite_getpwnam(const char *name, struct passwd **ret) {
        if (!name || !*name)
                return -EINVAL;
        uid_t uid;
        if (parse_uid(name, &uid) >= 0)
                return scan_passwd(uid, NULL, ret);
        return scan_passwd(0, name, ret);
}

int lite_getpwuid(uid_t uid, struct passwd **ret) {
        return scan_passwd(uid, NULL, ret);
}

int lite_getgrnam(const char *name, struct group **ret) {
        if (!name || !*name)
                return -EINVAL;
        gid_t id;
        bool numeric = parse_gid(name, &id) >= 0;
        _cleanup_fclose_ FILE *f = fopen("/etc/group", "re");
        if (!f)
                return -errno;

        _cleanup_free_ char *line = NULL;
        size_t capacity = 0;
        int r = -ESRCH;
        while (getline(&line, &capacity, f) >= 0) {
                char *nl = strchr(line, '\n');
                if (nl)
                        *nl = 0;
                /* name:passwd:gid:members */
                char *rest = line;
                char *gname = strsep(&rest, ":");
                char *pass = strsep(&rest, ":");
                char *gid_s = strsep(&rest, ":");
                if (!gname || !pass || !gid_s)
                        continue;
                gid_t gid;
                if (parse_gid(skip_id_padding(gid_s), &gid) < 0 ||
                    (numeric ? gid != id : !streq(gname, name)))
                        continue;

                size_t extra = strlen(gname) + 1 + strlen(pass) + 1 + sizeof(char*);
                struct group *gr = malloc(sizeof(struct group) + extra);
                if (!gr) {
                        r = -ENOMEM;
                        break;
                }
                char **mem = (char**) (gr + 1);
                char *fields[2] = { gname, pass };
                pack_strings((char*) (mem + 1), fields, ELEMENTSOF(fields));
                mem[0] = NULL; /* supplementary member list not needed here */
                *gr = (struct group) {
                        .gr_name = fields[0],
                        .gr_passwd = fields[1],
                        .gr_gid = gid,
                        .gr_mem = mem,
                };
                *ret = gr;
                r = 0;
                break;
        }
        return r;
}
