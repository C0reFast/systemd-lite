/* SPDX-License-Identifier: LGPL-2.1-or-later */

#include <errno.h>
#include <grp.h>
#include <netdb.h>
#include <pwd.h>
#include <stdio.h>
#include <string.h>

#include "macro.h"
#include "string-util.h"

/* Redirect vendored account lookups to the local files. The fget*ent APIs
 * parse records from an open stream without consulting nsswitch.conf. */
#define DEFINE_FILE_LOOKUP(name, type, key_type, path, next, matches)           \
        extern typeof(name) __wrap_##name;                                      \
        extern typeof(name##_r) __wrap_##name##_r;                              \
                                                                                \
        struct type* __wrap_##name(key_type key) {                              \
                FILE *file = fopen(path, "re");                                 \
                if (!file)                                                      \
                        return NULL;                                            \
                                                                                \
                struct type *entry;                                             \
                do {                                                            \
                        errno = 0;                                              \
                        entry = next(file);                                     \
                } while (entry && !(matches));                                  \
                                                                                \
                int error = feof(file) ? 0 : errno;                             \
                fclose(file);                                                   \
                errno = error;                                                  \
                return entry;                                                   \
        }                                                                       \
                                                                                \
        int __wrap_##name##_r(                                                  \
                        key_type key,                                           \
                        struct type *record,                                    \
                        char *buffer,                                           \
                        size_t size,                                            \
                        struct type **result) {                                 \
                                                                                \
                *result = NULL;                                                 \
                FILE *file = fopen(path, "re");                                 \
                if (!file)                                                      \
                        return errno;                                           \
                                                                                \
                struct type *entry;                                             \
                int error;                                                      \
                do                                                              \
                        error = next##_r(file, record, buffer, size, &entry);   \
                while (error == 0 && entry && !(matches));                      \
                                                                                \
                if (error == 0)                                                 \
                        *result = entry;                                        \
                else if (error == ENOENT && feof(file))                         \
                        error = 0;                                              \
                fclose(file);                                                   \
                return error;                                                   \
        }

DEFINE_FILE_LOOKUP(getpwnam, passwd, const char *, "/etc/passwd", fgetpwent, streq(entry->pw_name, key))
DEFINE_FILE_LOOKUP(getpwuid, passwd, uid_t, "/etc/passwd", fgetpwent, entry->pw_uid == key)
DEFINE_FILE_LOOKUP(getgrnam, group, const char *, "/etc/group", fgetgrent, streq(entry->gr_name, key))
DEFINE_FILE_LOOKUP(getgrgid, group, gid_t, "/etc/group", fgetgrent, entry->gr_gid == key)

/* sd-bus comes from the read-only vendor tree and includes a TCP parser.
 * The manager only uses Unix sockets and has no name resolver. */
extern typeof(getaddrinfo) __wrap_getaddrinfo;
extern typeof(freeaddrinfo) __wrap_freeaddrinfo;

int __wrap_getaddrinfo(
                const char *node _unused_,
                const char *service _unused_,
                const struct addrinfo *hints _unused_,
                struct addrinfo **result) {

        *result = NULL;
        return EAI_FAMILY;
}

void __wrap_freeaddrinfo(struct addrinfo *result) {
        assert(!result);
}
