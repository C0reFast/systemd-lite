/* SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once

#include <stdint.h>

#include "in-addr-util.h"
#include "socket-util.h"

int sockaddr_in_port_from_string_auto(
                const char *s,
                int *ret_family,
                union in_addr_union *ret_address,
                uint16_t *ret_port);

int sockaddr_listen_parse(SocketAddress *a, const char *s);

int sockaddr_listen_open(
                const SocketAddress *a,
                int flags,
                int backlog,
                mode_t directory_mode,
                mode_t socket_mode,
                bool pass_credentials);
