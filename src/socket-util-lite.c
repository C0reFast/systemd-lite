/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* Address parsing and listener creation for Listen*= settings. The parsing
 * mirrors socket_address_parse() from
 * vendor/systemd/src/shared/socket-netlink.c and the binding mirrors
 * socket_address_listen() from vendor/systemd/src/shared/socket-label.c,
 * restricted to the AF_UNIX and AF_INET/AF_INET6 forms this manager supports.
 * The vendored originals also cover vsock/netlink, %ifname scopes and SELinux
 * labels, which are non-goals here (no sd-netlink, no SELinux). Keep the
 * accepted syntax and binding semantics identical for the supported subset. */

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "alloc-util.h"
#include "fd-util.h"
#include "in-addr-util.h"
#include "log.h"
#include "mkdir.h"
#include "parse-util.h"
#include "socket-util-lite.h"
#include "socket-util.h"
#include "string-util.h"
#include "umask-util.h"

int sockaddr_in_port_from_string_auto(
                const char *s,
                int *ret_family,
                union in_addr_union *ret_address,
                uint16_t *ret_port) {

        int family, r;
        union in_addr_union a;
        uint16_t port = 0;
        const char *m;

        assert(s);
        assert(ret_port);

        m = strrchr(s, ':');
        if (m) {
                if (*s == '[') {
                        _cleanup_free_ char *ip_str = NULL;

                        if (m == s || *(m - 1) != ']')
                                return -EINVAL;

                        family = AF_INET6;

                        r = parse_ip_port(m + 1, &port);
                        if (r < 0)
                                return r;

                        ip_str = strndup(s + 1, m - s - 2);
                        if (!ip_str)
                                return -ENOMEM;

                        r = in_addr_from_string(family, ip_str, &a);
                        if (r < 0)
                                return r;
                } else {
                        /* First try IPv6 without port, then IPv4 with port. */
                        r = in_addr_from_string(AF_INET6, s, &a);
                        if (r < 0) {
                                _cleanup_free_ char *ip_str = NULL;

                                family = AF_INET;

                                ip_str = strndup(s, m - s);
                                if (!ip_str)
                                        return -ENOMEM;

                                r = in_addr_from_string(family, ip_str, &a);
                                if (r < 0)
                                        return r;

                                r = parse_ip_port(m + 1, &port);
                                if (r < 0)
                                        return r;
                        } else
                                family = AF_INET6;
                }
        } else {
                family = AF_INET;
                r = in_addr_from_string(family, s, &a);
                if (r < 0)
                        return r;
        }

        if (ret_family)
                *ret_family = family;
        if (ret_address)
                *ret_address = a;
        *ret_port = port;
        return 0;
}

int sockaddr_listen_parse(SocketAddress *a, const char *s) {
        uint16_t port;
        int r;

        assert(a);
        assert(s);

        r = socket_address_parse_unix(a, s);
        if (r != -EPROTO)
                return r;

        r = parse_ip_port(s, &port);
        if (r == -ERANGE)
                return r;
        if (r >= 0) {
                /* Just a port */
                if (socket_ipv6_is_supported())
                        *a = (SocketAddress) {
                                .sockaddr.in6 = {
                                        .sin6_family = AF_INET6,
                                        .sin6_port = htobe16(port),
                                        .sin6_addr = in6addr_any,
                                },
                                .size = sizeof(struct sockaddr_in6),
                        };
                else
                        *a = (SocketAddress) {
                                .sockaddr.in = {
                                        .sin_family = AF_INET,
                                        .sin_port = htobe16(port),
                                        .sin_addr.s_addr = INADDR_ANY,
                                },
                                .size = sizeof(struct sockaddr_in),
                        };
        } else {
                union in_addr_union address;
                int family;

                r = sockaddr_in_port_from_string_auto(s, &family, &address, &port);
                if (r < 0)
                        return r;

                if (port == 0) /* No port, no go. */
                        return -EINVAL;

                if (family == AF_INET)
                        *a = (SocketAddress) {
                                .sockaddr.in = {
                                        .sin_family = AF_INET,
                                        .sin_addr = address.in,
                                        .sin_port = htobe16(port),
                                },
                                .size = sizeof(struct sockaddr_in),
                        };
                else
                        *a = (SocketAddress) {
                                .sockaddr.in6 = {
                                        .sin6_family = AF_INET6,
                                        .sin6_addr = address.in6,
                                        .sin6_port = htobe16(port),
                                },
                                .size = sizeof(struct sockaddr_in6),
                        };
        }

        a->type = 0; /* filled in by the caller */
        a->protocol = 0;
        return 0;
}

/* A datagram probe never queues a stream connection on a live listener.
 * A different socket type gives EPROTOTYPE, a live datagram socket accepts
 * the connect, and a stale filesystem socket gives ECONNREFUSED. */
static bool socket_path_is_stale(const SocketAddress *a, const char *path) {
        struct stat before, after;
        if (lstat(path, &before) < 0 || !S_ISSOCK(before.st_mode))
                return false;
        _cleanup_close_ int probe = socket(AF_UNIX, SOCK_DGRAM|SOCK_CLOEXEC|SOCK_NONBLOCK, 0);
        if (probe < 0 || connect(probe, &a->sockaddr.sa, a->size) >= 0 || errno != ECONNREFUSED)
                return false;
        return lstat(path, &after) >= 0 && before.st_dev == after.st_dev && before.st_ino == after.st_ino;
}

int sockaddr_listen_open(
                const SocketAddress *a,
                int flags,
                int backlog,
                mode_t directory_mode,
                mode_t socket_mode,
                bool pass_credentials) {

        _cleanup_close_ int fd = -EBADF;
        const char *p;
        int r;

        assert(a);

        r = socket_address_verify(a, true);
        if (r < 0)
                return r;

        if (socket_address_family(a) == AF_INET6 && !socket_ipv6_is_supported())
                return -EAFNOSUPPORT;

        fd = RET_NERRNO(socket(socket_address_family(a), a->type | flags, a->protocol));
        if (fd < 0)
                return fd;

        r = setsockopt_int(fd, SOL_SOCKET, SO_REUSEADDR, true);
        if (r < 0)
                return r;

        if (pass_credentials && socket_address_family(a) == AF_UNIX) {
                r = setsockopt_int(fd, SOL_SOCKET, SO_PASSCRED, true);
                if (r < 0)
                        return r;
        }

        p = socket_address_get_path(a);
        if (p) {
                (void) mkdir_parents(p, directory_mode);

                WITH_UMASK(~socket_mode) {
                        r = RET_NERRNO(bind(fd, &a->sockaddr.sa, a->size));
                        if (r == -EADDRINUSE && socket_path_is_stale(a, p)) {
                                if (unlink(p) < 0)
                                        return r;
                                r = RET_NERRNO(bind(fd, &a->sockaddr.sa, a->size));
                        }
                        if (r < 0)
                                return r;
                }
        } else {
                if (bind(fd, &a->sockaddr.sa, a->size) < 0)
                        return -errno;
        }

        if (socket_address_can_accept(a))
                if (listen(fd, backlog) < 0)
                        return -errno;

        return TAKE_FD(fd);
}
