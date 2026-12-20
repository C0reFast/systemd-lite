/* SPDX-License-Identifier: LGPL-2.1-or-later */

/* D-Bus compatibility layer: org.freedesktop.systemd1 on the private socket
 * (and, when available, on the container's system bus). Signatures follow
 * vendor/systemd/man/org.freedesktop.systemd1.xml. */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <grp.h>
#include <inttypes.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include "sd-bus.h"
#include "sd-daemon.h"
#include "sd-event.h"
#include "sd-id128.h"

#include "alloc-util.h"
#include "architecture.h"
#include "bus-common-errors.h"
#include "bus-internal.h"
#include "bus-label.h"
#include "dirent-util.h"
#include "env-file.h"
#include "env-util.h"
#include "fd-util.h"
#include "fileio.h"
#include "format-util.h"
#include "glob-util.h"
#include "log.h"
#include "manager.h"
#include "mkdir.h"
#include "parse-util.h"
#include "path-util.h"
#include "process-util.h"
#include "set.h"
#include "signal-util.h"
#include "socket-util.h"
#include "string-util.h"
#include "strv.h"
#include "time-util.h"
#include "unit-name.h"
#include "user-util-lite.h"
#include "user-util.h"
#include "dbus-internal.h"

static int bus_connect_api(BusContext *c);
static int on_api_disconnected(
                sd_bus_message *message _unused_,
                void *userdata,
                sd_bus_error *error _unused_);
static int on_api_reconnect(sd_event_source *s _unused_, uint64_t usec _unused_, void *userdata);

/* --- direct-connection bus driver -------------------------------------------
 *
 * systemctl connects to the private socket without bus-client mode and never
 * sends Hello (see bus_connect_system_systemd() in the vendored source).
 * busctl --address= does enable bus-client mode and sends
 * org.freedesktop.DBus.Hello before any call. The vendored sd-bus server has
 * no built-in driver interface, so answer the small driver subset on direct
 * connections here. Message names/signatures follow the D-Bus specification
 * as used by sd-bus's bus_send_hello() and bus-control.c. */

static int bus_driver_filter(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        BusContext *c = ASSERT_PTR(userdata);
        sd_bus *bus = sd_bus_message_get_bus(message);
        const char *iface = sd_bus_message_get_interface(message);
        const char *member = sd_bus_message_get_member(message);
        int r;

        if (!sd_bus_message_is_method_call(message, NULL, NULL))
                return 0;
        PrivatePeer *peer = NULL;
        for (size_t i = 0; i < c->n_connections; i++)
                if (c->connections[i].bus == bus) {
                        peer = &c->connections[i];
                        break;
                }
        if (!peer)
                return 0;
        /* A bus client requires Hello's reply as its first message. Direct
         * systemctl clients skip Hello and begin with an ordinary method. */
        peer->received_method = true;
        if (streq_ptr(iface, "org.freedesktop.DBus.Monitoring") &&
            streq_ptr(member, "BecomeMonitor")) {
                /* busctl monitor: on a direct connection every message is
                 * already delivered to the peer. busctl waits for NameLost
                 * on its unique name before it starts printing (the broker
                 * sends this when a connection becomes a monitor), so emit
                 * it here after the method reply. */
                _cleanup_free_ char *unique = NULL;
                r = sd_bus_message_skip(message, "asu");
                if (r < 0)
                        return r;
                if (asprintf(&unique, ":1.%llu", (unsigned long long) peer->id) < 0)
                        return -ENOMEM;
                r = sd_bus_reply_method_return(message, NULL);
                if (r < 0)
                        return r;
                return sd_bus_emit_signal(bus, "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                          "NameLost", "s", unique);
        }
        if (!streq_ptr(iface, "org.freedesktop.DBus"))
                return 0;

        if (streq_ptr(member, "Hello")) {
                _cleanup_free_ char *name = NULL;
                uint64_t id = c->next_peer_id++;
                peer->id = id;
                if (asprintf(&name, ":1.%llu", (unsigned long long) id) < 0)
                        return -ENOMEM;
                return sd_bus_reply_method_return(message, "s", name);
        }
        if (STR_IN_SET(member, "AddMatch", "RemoveMatch")) {
                const char *rule;
                r = sd_bus_message_read(message, "s", &rule);
                if (r < 0)
                        return r;
                /* Direct connections receive all signals anyway; accept the
                 * rule so clients proceed. */
                return sd_bus_reply_method_return(message, NULL);
        }
        if (streq_ptr(member, "RequestName")) {
                const char *name;
                uint32_t flags;
                r = sd_bus_message_read(message, "su", &name, &flags);
                if (r < 0)
                        return r;
                /* Only our own name exists on a direct connection.
                 * Reply codes per the D-Bus specification. */
                return sd_bus_reply_method_return(message, "u",
                                                  streq_ptr(name, "org.freedesktop.systemd1") ? 4u : 1u);
        }
        if (streq_ptr(member, "ReleaseName")) {
                const char *name;
                r = sd_bus_message_read(message, "s", &name);
                if (r < 0)
                        return r;
                return sd_bus_reply_method_return(message, "u",
                                                  streq_ptr(name, "org.freedesktop.systemd1") ? 1u : 2u);
        }
        if (streq_ptr(member, "GetNameOwner")) {
                const char *name;
                r = sd_bus_message_read(message, "s", &name);
                if (r < 0)
                        return r;
                if (streq_ptr(name, "org.freedesktop.systemd1"))
                        return sd_bus_reply_method_return(message, "s", "org.freedesktop.systemd1");
                return sd_bus_error_setf(error, SD_BUS_ERROR_NAME_HAS_NO_OWNER,
                                         "Name %s has no owner.", name);
        }
        if (streq_ptr(member, "NameHasOwner")) {
                const char *name;
                r = sd_bus_message_read(message, "s", &name);
                if (r < 0)
                        return r;
                return sd_bus_reply_method_return(message, "b",
                                                  streq_ptr(name, "org.freedesktop.systemd1"));
        }
        if (streq_ptr(member, "ListNames")) {
                _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
                r = sd_bus_message_new_method_return(message, &reply);
                if (r < 0)
                        return r;
                r = sd_bus_message_append(reply, "as", 1, "org.freedesktop.systemd1");
                if (r < 0)
                        return r;
                return sd_bus_send(bus, reply, NULL);
        }
        if (streq_ptr(member, "GetId")) {
                sd_id128_t id;
                r = sd_bus_get_bus_id(bus, &id);
                if (r < 0)
                        return r;
                return sd_bus_reply_method_return(message, "s", SD_ID128_TO_STRING(id));
        }

        return sd_bus_error_setf(error, SD_BUS_ERROR_UNKNOWN_METHOD,
                                 "Unknown method '%s' on interface '%s'.",
                                 strna(member), strna(iface));
}

/* --- connection management ------------------------------------------------------ */

/* Per-connection disconnect notification for direct (private socket) peers.
 * sd_bus_track only works on bus-client connections; on a direct connection
 * sd-bus closes the bus when the peer hangs up, so a filter watching for the
 * local Disconnected signal is the equivalent hook. */
typedef struct PeerWatch {
        sd_bus *bus;
        sd_bus_slot *slot;
        void (*handler)(void *userdata);
        void *userdata;
        struct PeerWatch *next;
} PeerWatch;

static PeerWatch* peer_watch_free(PeerWatch *w) {
        if (!w)
                return NULL;

        sd_bus_slot_unref(w->slot);
        return mfree(w);
}

static int on_peer_disconnected(
                sd_bus_message *message _unused_,
                void *userdata,
                sd_bus_error *error _unused_) {

        PeerWatch *w = ASSERT_PTR(userdata);

        if (w->handler)
                w->handler(w->userdata);
        return 0;
}

static int bus_context_watch_peer(Manager *m, sd_bus *bus, void (*handler)(void *userdata), void *userdata) {
        BusContext *c = m->bus;
        PeerWatch *w;
        int r;

        if (!c)
                return -ENOTCONN;
        w = new0(PeerWatch, 1);
        if (!w)
                return -ENOMEM;
        *w = (PeerWatch) { .bus = bus, .handler = handler, .userdata = userdata };
        r = sd_bus_match_signal(bus, &w->slot, "org.freedesktop.DBus.Local",
                                "/org/freedesktop/DBus/Local", "org.freedesktop.DBus.Local",
                                "Disconnected", on_peer_disconnected, w);
        if (r < 0) {
                free(w);
                return r;
        }
        w->next = c->peers;
        c->peers = w;
        return 0;
}

static sd_bus* bus_context_sender_bus(Manager *m, sd_bus_message *message) {
        BusContext *c = m->bus;
        sd_bus *bus = sd_bus_message_get_bus(message);

        if (!c || !bus)
                return NULL;
        if (bus == c->api_bus)
                return bus;
        for (size_t i = 0; i < c->n_connections; i++)
                if (c->connections[i].bus == bus)
                        return bus;
        return NULL;
}

/* --- unit references ---------------------------------------------------------
 * bus_unit_track_add_sender()/Ref()/Unref() in the pinned src/core/dbus-unit.c.
 * Bus clients are tracked by name; direct peers by connection lifetime. */

typedef struct UnitRef {
        Unit *unit;
        sd_bus *bus;                 /* direct connection, or NULL for a bus name */
        unsigned n;
        struct UnitRef *next;
} UnitRef;

static void unit_ref_drop(UnitRef *r) {
        BusContext *c = r->unit->manager->bus;
        UnitRef **p = &c->unit_refs;

        while (*p) {
                if (*p == r) {
                        *p = r->next;
                        break;
                }
                p = &(*p)->next;
        }

        for (PeerWatch **w = &c->peers; *w; w = &(*w)->next)
                if ((*w)->userdata == r) {
                        PeerWatch *dead = *w;
                        *w = dead->next;
                        peer_watch_free(dead);
                        break;
                }
        free(r);
}

static void unit_ref_peer_gone(void *userdata) {
        UnitRef *r = ASSERT_PTR(userdata);
        Unit *u = r->unit;

        unit_ref_drop(r);
        /* The client that pinned the unit is gone: let the GC decide. */
        manager_gc_units(u->manager);
}

static int unit_refs_ensure_track(Unit *u) {
        BusContext *c = u->manager->bus;
        int r;

        if (u->refs || !c || !c->api_bus)
                return 0;
        r = sd_bus_track_new(c->api_bus, &u->refs, NULL, NULL);
        if (r < 0)
                return r;
        return sd_bus_track_set_recursive(u->refs, true);
}

int bus_unit_add_ref(Unit *u, sd_bus_message *message) {
        sd_bus *bus = bus_context_sender_bus(u->manager, message);
        int r;

        if (!bus)
                return -ENOTCONN;
        u->was_referenced = true;
        if (sd_bus_is_bus_client(bus) > 0) {
                r = unit_refs_ensure_track(u);
                if (r < 0)
                        return r;
                if (!u->refs)
                        return -ENOTCONN;
                return sd_bus_track_add_sender(u->refs, message);
        }
        for (UnitRef *q = u->manager->bus ? u->manager->bus->unit_refs : NULL; q; q = q->next)
                if (q->unit == u && q->bus == bus) {
                        q->n++;
                        return 0;
                }
        UnitRef *r2 = new0(UnitRef, 1);
        if (!r2)
                return -ENOMEM;
        *r2 = (UnitRef) { .unit = u, .bus = bus, .n = 1 };
        r = bus_context_watch_peer(u->manager, bus, unit_ref_peer_gone, r2);
        if (r < 0) {
                free(r2);
                return r;
        }
        r2->next = u->manager->bus->unit_refs;
        u->manager->bus->unit_refs = r2;
        return 0;
}

int bus_unit_remove_ref(Unit *u, sd_bus_message *message) {
        sd_bus *bus = bus_context_sender_bus(u->manager, message);

        if (!bus)
                return -ENOTCONN;
        if (sd_bus_is_bus_client(bus) > 0) {
                if (!u->refs)
                        return -EUNATCH;
                return sd_bus_track_remove_sender(u->refs, message);
        }
        for (UnitRef *q = u->manager->bus ? u->manager->bus->unit_refs : NULL; q; q = q->next)
                if (q->unit == u && q->bus == bus) {
                        if (q->n > 1) {
                                q->n--;
                                return 0;
                        }
                        unit_ref_drop(q);
                        return 0;
                }
        return -EUNATCH;
}

unsigned bus_unit_ref_count(Unit *u) {
        unsigned n = sd_bus_track_count(u->refs);

        for (UnitRef *q = u->manager->bus ? u->manager->bus->unit_refs : NULL; q; q = q->next)
                if (q->unit == u)
                        n += q->n;
        return n;
}

static void bus_unit_release_refs(Unit *u) {
        for (UnitRef *q = u->manager->bus ? u->manager->bus->unit_refs : NULL, *next; q; q = next) {
                next = q->next;
                if (q->unit == u)
                        unit_ref_drop(q);
        }
        u->refs = sd_bus_track_unref(u->refs);
}

static int private_disconnected(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        BusContext *c = userdata;
        sd_bus *bus = sd_bus_message_get_bus(message);

        for (size_t i = 0; i < c->n_connections; i++)
                if (c->connections[i].bus == bus) {
                        size_t last = --c->n_connections;
                        c->connections[i] = c->connections[last];
                        sd_bus_unref(bus);
                        break;
                }
        return 0; /* let the unit-reference disconnect handlers run too */
}

static int bus_on_connection(
                sd_event_source *s _unused_,
                int fd,
                uint32_t revents _unused_,
                void *userdata) {

        BusContext *c = ASSERT_PTR(userdata);
        _cleanup_(sd_bus_close_unrefp) sd_bus *bus = NULL;
        _cleanup_close_ int nfd = -EBADF;
        struct ucred ucred;
        sd_id128_t id;
        int r;

        nfd = accept4(fd, NULL, NULL, SOCK_NONBLOCK|SOCK_CLOEXEC);
        if (nfd < 0)
                return 0;

        r = getpeercred(nfd, &ucred);
        if (r < 0)
                return 0;
        if (ucred.uid != 0 && ucred.uid != geteuid()) {
                log_warning("Refusing private connection from UID " UID_FMT ".", ucred.uid);
                return 0;
        }

        r = sd_bus_new(&bus);
        if (r < 0)
                return 0;
        r = sd_bus_set_fd(bus, nfd, nfd);
        if (r < 0)
                return 0;
        TAKE_FD(nfd);

        assert_se(sd_id128_randomize(&id) >= 0);
        /* The private peer UID was checked before accepting this fd. */
        r = sd_bus_set_trusted(bus, true);
        if (r < 0)
                return 0;
        r = sd_bus_set_server(bus, 1, id);
        if (r < 0)
                return 0;
        r = sd_bus_negotiate_creds(bus, 1, SD_BUS_CREDS_PID|SD_BUS_CREDS_UID|SD_BUS_CREDS_EUID);
        if (r < 0)
                return 0;
        r = sd_bus_set_sender(bus, "org.freedesktop.systemd1");
        if (r < 0)
                return 0;
        r = sd_bus_start(bus);
        if (r < 0)
                return 0;
        r = sd_bus_attach_event(bus, c->manager->event, SD_EVENT_PRIORITY_NORMAL);
        if (r < 0)
                return 0;
        r = sd_bus_add_filter(bus, NULL, bus_driver_filter, c);
        if (r < 0)
                return 0;
        r = bus_setup_vtables(c, bus);
        if (r < 0)
                return 0;

        r = sd_bus_match_signal(bus, NULL, "org.freedesktop.DBus.Local", "/org/freedesktop/DBus/Local",
                                "org.freedesktop.DBus.Local", "Disconnected", private_disconnected, c);
        if (r < 0)
                return 0;
        if (!GREEDY_REALLOC(c->connections, c->n_connections + 1))
                return 0;
        c->connections[c->n_connections++] = (PrivatePeer) { .bus = TAKE_PTR(bus) };
        return 0;
}

static int on_api_connected(sd_bus_message *message, void *userdata, sd_bus_error *error);

static int bus_connect_api(BusContext *c) {
        _cleanup_(sd_bus_close_unrefp) sd_bus *bus = NULL;
        _cleanup_free_ char *address = NULL;
        const char *e;
        int r;

        if (c->manager->user_mode) {
                _cleanup_free_ char *escaped = NULL;
                e = secure_getenv("XDG_RUNTIME_DIR");
                if (!e)
                        return -ENOMEDIUM;
                escaped = bus_address_escape(e);
                if (!escaped)
                        return -ENOMEM;
                address = strjoin("unix:path=", escaped, "/bus");
        } else {
                e = secure_getenv("DBUS_SYSTEM_BUS_ADDRESS");
                for (const char *entry = e; entry; ) {
                        if (*entry && *entry != ';' && !startswith(entry, "unix:"))
                                return -EPROTONOSUPPORT;

                        entry = strchr(entry, ';');
                        if (entry)
                                entry++;
                }
                address = strdup(e ?: "unix:path=/run/dbus/system_bus_socket");
        }
        if (!address)
                return -ENOMEM;

        r = sd_bus_new(&bus);
        if (r < 0)
                return r;
        r = sd_bus_set_address(bus, address);
        if (r < 0)
                return r;
        r = sd_bus_set_bus_client(bus, true);
        if (r < 0)
                return r;
        r = sd_bus_set_watch_bind(bus, true);
        if (r < 0)
                return r;
        r = sd_bus_set_connected_signal(bus, true);
        if (r < 0)
                return r;
        r = sd_bus_start(bus);
        if (r < 0)
                return r;
        r = sd_bus_attach_event(bus, c->manager->event, SD_EVENT_PRIORITY_NORMAL);
        if (r < 0)
                return r;
        r = bus_setup_vtables(c, bus);
        if (r < 0)
                return r;
        /* Claim the well-known name only once the bus socket is actually
         * connected; a synchronous RequestName here would block the event
         * loop inside bus_ensure_running() while watch_bind waits. */
        r = sd_bus_match_signal(bus, NULL, "org.freedesktop.DBus.Local",
                                "/org/freedesktop/DBus/Local", "org.freedesktop.DBus.Local",
                                "Connected", on_api_connected, c);
        if (r < 0)
                return r;
        r = sd_bus_match_signal(bus, NULL, "org.freedesktop.DBus.Local",
                                "/org/freedesktop/DBus/Local", "org.freedesktop.DBus.Local",
                                "Disconnected", on_api_disconnected, c);
        if (r < 0)
                return r;
        c->api_bus = TAKE_PTR(bus);
        for (Unit *u = c->manager->units; u; u = u->next)
                if (u->service_kind == SERVICE_DBUS && u->main_pid > 0)
                        (void) bus_unit_watch_name(u);
        return 0;
}

static int on_api_connected(sd_bus_message *message, void *userdata _unused_, sd_bus_error *error _unused_) {
        int r;

        r = sd_bus_request_name(sd_bus_message_get_bus(message), "org.freedesktop.systemd1", 0);
        if (r < 0)
                log_warning_errno(r, "Failed to request org.freedesktop.systemd1 on the bus: %m");
        return 0;
}

static int on_api_disconnected(sd_bus_message *message, void *userdata, sd_bus_error *error);

static int bus_api_arm_reconnect(BusContext *c) {
        int r;

        if (c->api_reconnect)
                return 0;
        r = sd_event_add_time_relative(c->manager->event, &c->api_reconnect, CLOCK_MONOTONIC,
                                       USEC_PER_SEC, 0, on_api_reconnect, c);
        if (r < 0)
                return r;
        return sd_event_source_set_enabled(c->api_reconnect, SD_EVENT_ONESHOT);
}

static int on_api_disconnected(
                sd_bus_message *message _unused_,
                void *userdata,
                sd_bus_error *error _unused_) {

        BusContext *c = ASSERT_PTR(userdata);

        /* The broker went away (restart, reload): drop the dead connection
         * and keep trying; watch_bind alone only covers the initial connect. */
        log_info("Lost connection to the message bus; reconnecting.");
        for (Unit *u = c->manager->units; u; u = u->next) {
                bus_unit_unwatch_name(u);
                /* Unique names and their tracks belong to this bus instance.
                 * Direct peers use independent UnitRef records. */
                u->refs = sd_bus_track_unref(u->refs);
        }
        c->api_bus = sd_bus_close_unref(c->api_bus);
        c->subscribed = sd_bus_track_unref(c->subscribed);
        return bus_api_arm_reconnect(c);
}

static int on_api_reconnect(sd_event_source *s _unused_, uint64_t usec _unused_, void *userdata) {
        BusContext *c = ASSERT_PTR(userdata);
        int r;

        c->api_reconnect = sd_event_source_disable_unref(c->api_reconnect);
        if (c->api_bus)
                return 0;
        r = bus_connect_api(c);
        if (r < 0) {
                log_debug_errno(r, "Message bus not reachable yet: %m");
                return bus_api_arm_reconnect(c);
        }
        return 0;
}

int bus_context_new(Manager *m) {
        _cleanup_free_ BusContext *c = NULL;
        _cleanup_free_ char *private_path = NULL;
        _cleanup_close_ int fd = -EBADF;
        struct sockaddr_un sa = { .sun_family = AF_UNIX };
        int r;

        c = new0(BusContext, 1);
        if (!c)
                return -ENOMEM;
        c->manager = m;
        c->private_fd = -EBADF;

        private_path = path_join(m->runtime_root, "systemd/private");
        if (!private_path)
                return -ENOMEM;
        r = mkdir_parents(private_path, 0755);
        if (r < 0 && r != -EEXIST)
                return r;
        if (strlen(private_path) >= sizeof(sa.sun_path))
                return -ENAMETOOLONG;
        strcpy(sa.sun_path, private_path);
        (void) sockaddr_un_unlink(&sa);

        fd = socket(AF_UNIX, SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK, 0);
        if (fd < 0)
                return -errno;
        if (bind(fd, (struct sockaddr*) &sa, offsetof(struct sockaddr_un, sun_path) + strlen(sa.sun_path) + 1) < 0)
                return -errno;
        if (chmod(private_path, 0600) < 0)
                return -errno;
        if (listen(fd, SOMAXCONN) < 0)
                return -errno;

        r = sd_event_add_io(m->event, &c->private_source, fd, EPOLLIN, bus_on_connection, c);
        if (r < 0)
                return r;
        c->private_fd = TAKE_FD(fd);

        m->bus = TAKE_PTR(c);

        /* Best-effort connection to the container's message bus; the private
         * socket works regardless. */
        r = bus_connect_api(m->bus);
        if (r == -EPROTONOSUPPORT)
                log_warning("DBUS_SYSTEM_BUS_ADDRESS supports only unix: addresses.");
        else if (r < 0) {
                log_debug_errno(r, "Not connected to system bus (private socket only): %m");
                /* watch_bind only covers a socket that appears later; when
                 * the connect fails outright (broker not up yet, stale
                 * inode), keep retrying like on_api_disconnected does. */
                (void) bus_api_arm_reconnect(m->bus);
        }
        return 0;
}

void manager_clear_bus(Manager *m) {
        BusContext *c = m->bus;
        _cleanup_free_ char *private_path = NULL;

        if (!c)
                return;
        while (c->unit_refs)
                unit_ref_drop(c->unit_refs);
        while (c->peers) {
                PeerWatch *w = c->peers;
                c->peers = w->next;
                peer_watch_free(w);
        }
        sd_event_source_disable_unref(c->api_reconnect);
        for (size_t i = 0; i < c->n_connections; i++)
                sd_bus_close_unref(c->connections[i].bus);
        free(c->connections);
        sd_bus_track_unref(c->subscribed);
        sd_bus_close_unref(c->api_bus);
        sd_event_source_disable_unref(c->private_source);
        if (c->private_fd >= 0) {
                private_path = path_join(m->runtime_root, "systemd/private");
                if (private_path)
                        (void) unlink(private_path);
                safe_close(c->private_fd);
        }
        free(c);
        m->bus = NULL;
}

/* --- signals --------------------------------------------------------------------- */

static sd_bus* next_signal_peer(BusContext *c, size_t *index) {
        while (*index < c->n_connections) {
                PrivatePeer *peer = &c->connections[(*index)++];
                if (peer->received_method)
                        return peer->bus;
        }
        return NULL;
}

void bus_emit_all(
                Manager *m,
                const char *path,
                const char *interface,
                const char *member,
                const char *types,
                ...) {

        BusContext *c = m->bus;
        sd_bus *bus;
        if (!c)
                return;

        for (size_t i = 0; (bus = next_signal_peer(c, &i)); ) {
                va_list ap;
                va_start(ap, types);
                (void) sd_bus_emit_signalv(bus, path, interface, member, types, ap);
                va_end(ap);
        }
        /* watch_bind can wait indefinitely. No subscriber can observe these
         * signals until the public bus is connected, so never queue them. */
        if (c->api_bus && sd_bus_is_ready(c->api_bus) > 0) {
                va_list ap;
                va_start(ap, types);
                (void) sd_bus_emit_signalv(c->api_bus, path, interface, member, types, ap);
                va_end(ap);
        }
}

void bus_unit_send_change(Unit *u) {
        BusContext *c = u->manager->bus;
        sd_bus *bus;
        if (!c)
                return;

        /* bus_foreach_bus() in the pinned src/core/dbus.c: the API bus gets
         * unit signals when somebody subscribed or when the unit itself is
         * referenced by a bus client (systemd-run --wait, dbus-broker's
         * activation watch); neither calls Subscribe(). */
        bool api = c->api_bus && sd_bus_is_ready(c->api_bus) > 0 &&
                   ((c->subscribed && sd_bus_track_count(c->subscribed) > 0) ||
                    bus_unit_ref_count(u) > 0);

        /* systemctl status / systemd-run --wait watch these: the unit result
         * and main exit status must travel with the state change. */
        for (size_t i = 0; (bus = next_signal_peer(c, &i)); )
                (void) sd_bus_emit_properties_changed(bus, u->bus_path,
                                                      "org.freedesktop.systemd1.Unit",
                                                      "ActiveState", "SubState", NULL);
        if (api)
                (void) sd_bus_emit_properties_changed(c->api_bus, u->bus_path,
                                                      "org.freedesktop.systemd1.Unit",
                                                      "ActiveState", "SubState", NULL);
        if (u->type == UNIT_SERVICE) {
                static const char *const service_props[] = {
                        "Result", "ReloadResult", "ExecMainStatus", "ExecMainCode", "ExecMainPID", "MainPID",
                        "ExecMainExitTimestamp", "ExecMainExitTimestampMonotonic",
                        "InactiveEnterTimestamp", "InactiveEnterTimestampMonotonic",
                        "ActiveEnterTimestamp", "ActiveEnterTimestampMonotonic",
                        "InactiveExitTimestamp", "InactiveExitTimestampMonotonic",
                        "StatusText", "NRestarts", NULL,
                };
                /* Job lives on the Unit interface, not Service. */
                static const char *const unit_extra_props[] = { "Job", NULL };
                for (size_t i = 0; (bus = next_signal_peer(c, &i)); )
                        (void) sd_bus_emit_properties_changed_strv(bus, u->bus_path,
                                                                   "org.freedesktop.systemd1.Service",
                                                                   (char**) service_props);
                if (api)
                        (void) sd_bus_emit_properties_changed_strv(c->api_bus, u->bus_path,
                                                                   "org.freedesktop.systemd1.Service",
                                                                   (char**) service_props);
                for (size_t i = 0; (bus = next_signal_peer(c, &i)); )
                        (void) sd_bus_emit_properties_changed_strv(bus, u->bus_path,
                                                                   "org.freedesktop.systemd1.Unit",
                                                                   (char**) unit_extra_props);
                if (api)
                        (void) sd_bus_emit_properties_changed_strv(c->api_bus, u->bus_path,
                                                                   "org.freedesktop.systemd1.Unit",
                                                                   (char**) unit_extra_props);
        }
}

void bus_unit_new(Unit *u) {
        bus_emit_all(u->manager, "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager",
                     "UnitNew", "so", u->name, u->bus_path);
}

void bus_unit_removed(Unit *u) {
        BusContext *c = u->manager->bus;
        sd_bus *bus;

        bus_unit_release_refs(u);
        if (c) {
                for (size_t i = 0; (bus = next_signal_peer(c, &i)); )
                        (void) sd_bus_emit_object_removed(bus, u->bus_path);
                if (c->api_bus && sd_bus_is_ready(c->api_bus) > 0)
                        (void) sd_bus_emit_object_removed(c->api_bus, u->bus_path);
        }
        bus_emit_all(u->manager, "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager",
                     "UnitRemoved", "so", u->name, u->bus_path);
}

void bus_job_removed(Manager *m, Job *j) {
        bus_emit_all(m, "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager",
                     "JobRemoved", "uoss", j->id, j->path, j->unit->name, j->result ?: "done");
}

void bus_job_new(Manager *m, Job *j) {
        bus_emit_all(m, "/org/freedesktop/systemd1", "org.freedesktop.systemd1.Manager",
                     "JobNew", "uos", j->id, j->path, j->unit->name);
}

/* --- Type=dbus name tracking ------------------------------------------------
 *
 * Readiness of a Type=dbus service is the appearance of its BusName= on the
 * message bus (service_enter_running on BUS_NAME_ACQUIRED in the pinned
 * src/core/service.c). Watch NameOwnerChanged on the API connection and ask
 * for the current owner once, so a name acquired before the watch was
 * installed is not missed. Losing the name deactivates the service. */

static void bus_name_acquired(Unit *u) {
        if (u->bus_name_owned)
                return;
        u->bus_name_owned = true;
        if (u->type == UNIT_SERVICE && u->service_kind == SERVICE_DBUS &&
            u->phase == PHASE_MAIN && u->main_pid > 0) {
                unit_start_post_or_running(u);
        }
}

static void bus_name_lost(Unit *u) {
        if (!u->bus_name_owned)
                return;
        u->bus_name_owned = false;
        if (u->type == UNIT_SERVICE && u->service_kind == SERVICE_DBUS &&
            u->active_state == UNIT_ACTIVE && !u->stop_requested) {
                /* service_bus_name_owner_change() -> service_enter_running()
                 * -> service_good(): with the name gone a RUNNING service is
                 * no longer good and stops cleanly; a vanished name is not
                 * by itself a failure (the child's SIGCHLD may still be
                 * queued behind this signal). While still ACTIVATING keep
                 * waiting: upstream SERVICE_START only acts on a new owner,
                 * so a crash before acquiring the name is reported by
                 * unit_child_exited(), and a clean exit without the name
                 * settles dead there too. */
                unit_stop_now(u);
        }
}

static int on_name_owner_changed(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Unit *u = ASSERT_PTR(userdata);
        const char *name, *old_owner, *new_owner;
        int r;

        r = sd_bus_message_read(message, "sss", &name, &old_owner, &new_owner);
        if (r < 0)
                return r;
        if (!streq_ptr(name, u->bus_name))
                return 0;
        if (isempty(new_owner))
                bus_name_lost(u);
        else
                bus_name_acquired(u);
        return 0;
}

static int on_get_name_owner(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Unit *u = ASSERT_PTR(userdata);
        const char *owner;
        int r;

        if (sd_bus_message_is_method_error(message, NULL)) {
                if (u->active_state == UNIT_ACTIVE && sd_bus_message_is_method_error(message, SD_BUS_ERROR_NAME_HAS_NO_OWNER))
                        (void) unit_stop_now(u);
                return 0;
        }
        r = sd_bus_message_read(message, "s", &owner);
        if (r < 0)
                return r;
        if (!isempty(owner))
                bus_name_acquired(u);
        return 0;
}

int bus_unit_watch_name(Unit *u) {
        BusContext *c = u->manager->bus;
        _cleanup_(sd_bus_slot_unrefp) sd_bus_slot *slot = NULL;
        int r;

        if (!c || !c->api_bus || !u->bus_name)
                return -ENOTCONN;
        if (u->bus_name_slot)
                return 0;

        r = sd_bus_match_signal_async(c->api_bus, &slot, "org.freedesktop.DBus",
                                      "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                      "NameOwnerChanged", on_name_owner_changed, NULL, u);
        if (r < 0)
                return r;
        /* Filter by name in the callback: sd-bus matches cannot express arg0
         * for NameOwnerChanged without a full match string. */
        r = sd_bus_call_method_async(c->api_bus, &u->owner_query, "org.freedesktop.DBus",
                                     "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                     "GetNameOwner", on_get_name_owner, u, "s", u->bus_name);
        if (r < 0)
                return r;
        u->bus_name_slot = TAKE_PTR(slot);
        return 0;
}

void bus_unit_unwatch_name(Unit *u) {
        u->owner_query = sd_bus_slot_unref(u->owner_query);
        u->bus_name_slot = sd_bus_slot_unref(u->bus_name_slot);
        u->bus_name_owned = false;
}
