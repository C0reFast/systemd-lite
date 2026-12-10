/* SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once

#include <grp.h>
#include <pwd.h>
#include <sys/types.h>

/* passwd/group lookups against /etc/passwd and /etc/group only. glibc's
 * getpwnam/getpwuid (and the _r variants) dlopen NSS modules listed in
 * /etc/nsswitch.conf; a static binary must not do that, and distro images
 * list modules (sss) whose .so is absent, crashing glibc with SIGFPE.
 * Same shape as the vendored getpwnam_malloc()/getpwuid_malloc() API; the
 * returned struct and its strings live in one allocation freed by free(). */
int lite_getpwnam(const char *name, struct passwd **ret);
int lite_getpwuid(uid_t uid, struct passwd **ret);
int lite_getgrnam(const char *name, struct group **ret);
