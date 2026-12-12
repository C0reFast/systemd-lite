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

typedef struct PrivatePeer {
        sd_bus *bus;
        uint64_t id;
        bool received_method;
} PrivatePeer;

typedef struct BusContext {
        Manager *manager;
        int private_fd;
        sd_event_source *private_source;
        sd_bus *api_bus;             /* client connection to dbus-broker */
        PrivatePeer *connections;        /* accepted private connections */
        size_t n_connections;
        sd_bus_track *subscribed;
        uint64_t next_peer_id;       /* synthetic unique names for Hello */
        struct UnitRef *unit_refs;   /* references held by direct connections */
        struct PeerWatch *peers;     /* per-connection disconnect callbacks */
        sd_event_source *api_reconnect;
} BusContext;

static void bus_unit_new(Unit *u);
static int bus_unit_add_ref(Unit *u, sd_bus_message *message);
static int bus_unit_remove_ref(Unit *u, sd_bus_message *message);
static int bus_setup_vtables(BusContext *c, sd_bus *bus);
static int bus_connect_api(BusContext *c);
static int on_api_reconnect(sd_event_source *s, uint64_t usec, void *userdata);
static int on_api_disconnected(sd_bus_message *message, void *userdata, sd_bus_error *error);
static void bus_emit_all(
                Manager *m,
                const char *path,
                const char *interface,
                const char *member,
                const char *types,
                ...);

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

/* --- helpers --------------------------------------------------------------- */

static int append_strv(sd_bus_message *m, char *const *l) {
        return sd_bus_message_append_strv(m, (char**) l);
}

static int append_empty_strv(sd_bus_message *m) {
        return sd_bus_message_append_strv(m, NULL);
}

#define PROP_GETTER(name, expr)                                                 \
        static int name(                                                        \
                        sd_bus *bus _unused_,                                   \
                        const char *path _unused_,                              \
                        const char *interface _unused_,                         \
                        const char *property _unused_,                          \
                        sd_bus_message *reply,                                  \
                        void *userdata,                                         \
                        sd_bus_error *error _unused_) {                         \
                                                                                \
                Unit *u = ASSERT_PTR(userdata);                                 \
                                                                                \
                return sd_bus_message_append(reply, "s", (expr) ?: "");         \
        }

PROP_GETTER(unit_prop_id, u->name)
PROP_GETTER(unit_prop_description, u->description ?: u->name)
PROP_GETTER(unit_prop_load_state, unit_load_state_to_string(u->load_state))
PROP_GETTER(unit_prop_active_state, unit_active_state_to_string(u->active_state))
PROP_GETTER(unit_prop_sub_state, u->substate)
PROP_GETTER(unit_prop_fragment_path, u->fragment_path)
PROP_GETTER(unit_prop_result, u->result)
PROP_GETTER(unit_prop_reload_result, u->reload_result ?: "success")
PROP_GETTER(unit_prop_status_text, u->status_text)
PROP_GETTER(unit_prop_pid_file, u->pid_file)
PROP_GETTER(unit_prop_working_directory, u->working_directory)
PROP_GETTER(unit_prop_type, service_kind_to_string(u->service_kind))
PROP_GETTER(unit_prop_restart, restart_policy_to_string(u->restart_policy))
PROP_GETTER(unit_prop_kill_mode, kill_mode_to_string(u->kill_mode))
PROP_GETTER(unit_prop_user, u->user)
PROP_GETTER(unit_prop_group, u->group)
PROP_GETTER(unit_prop_notify_access, notify_access_to_string(u->notify_access))

static int unit_prop_strv(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        char *const *l = NULL;

        if (streq(property, "PassEnvironment"))
                l = u->pass_environment;
        else if (streq(property, "UnsetEnvironment"))
                l = u->unset_environment;
        return append_strv(reply, l);
}

static int unit_prop_refs(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        _cleanup_strv_free_ char **refs = NULL;

        for (const char *n = sd_bus_track_first(u->refs); n; n = sd_bus_track_next(u->refs))
                if (strv_extend(&refs, n) < 0)
                        return -ENOMEM;
        return append_strv(reply, refs);
}

static int unit_prop_unit_file_state(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        _cleanup_free_ char *state = NULL;

        (void) unit_file_state(u, &state);
        return sd_bus_message_append(reply, "s", state ?: "");
}

static int unit_prop_names(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "as", 1, u->name);
}

static int unit_prop_load_error(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);

        switch (u->load_state) {
        case UNIT_LOADED:
                return sd_bus_message_append(reply, "(ss)", NULL, NULL);
        case UNIT_NOT_FOUND:
                return sd_bus_message_append(reply, "(ss)", BUS_ERROR_NO_SUCH_UNIT, "Unit not found.");
        case UNIT_MASKED:
                return sd_bus_message_append(reply, "(ss)", BUS_ERROR_UNIT_MASKED, "Unit is masked.");
        case UNIT_BAD_SETTING:
                return sd_bus_message_append(reply, "(ss)", BUS_ERROR_BAD_UNIT_SETTING,
                                             u->load_error ?: "Bad unit setting.");
        case UNIT_ERROR:
                return sd_bus_message_append(reply, "(ss)", SD_BUS_ERROR_FAILED,
                                             u->load_error ?: "Unit failed to load.");
        default:
                return sd_bus_message_append(reply, "(ss)", BUS_ERROR_NO_SUCH_UNIT,
                                             u->load_error ?: "Unit failed to load.");
        }
}

/* bus_unit_validate_load_state() in the pinned src/core/dbus-unit.c: the
 * documented error name per load state, so clients (and dbus-broker) see
 * "is masked" instead of "not found" for a /dev/null mask. */
static int unit_validate_load_state(Unit *u, sd_bus_error *error) {
        switch (u->load_state) {
        case UNIT_LOADED:
                return 0;
        case UNIT_NOT_FOUND:
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not found.", u->name);
        case UNIT_BAD_SETTING:
                return sd_bus_error_setf(error, BUS_ERROR_BAD_UNIT_SETTING,
                                         "Unit %s has a bad unit file setting.", u->name);
        case UNIT_ERROR:
                return sd_bus_error_set_errnof(error, u->load_error ? EIO : 0,
                                               "Unit %s failed to load properly, please adjust/correct and reload service manager: %s",
                                               u->name, strempty(u->load_error));
        case UNIT_MASKED:
                return sd_bus_error_setf(error, BUS_ERROR_UNIT_MASKED, "Unit %s is masked.", u->name);
        default:
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unexpected load state of unit %s", u->name);
        }
}

static int unit_prop_job(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        Job *j = u->job;

        return sd_bus_message_append(reply, "(uo)",
                                     j && !j->finished ? j->id : 0,
                                     j && !j->finished ? j->path : "/");
}

static int unit_prop_invocation_id(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_append(reply, "ay", 0);
}

static int unit_prop_empty_conditions(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_open_container(reply, 'a', "(sbbsi)") ?:
               sd_bus_message_close_container(reply);
}

static int unit_prop_empty_activation_details(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_open_container(reply, 'a', "(ss)") ?:
               sd_bus_message_close_container(reply);
}

static int unit_prop_empty_triples(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_open_container(reply, 'a', "(sst)") ?:
               sd_bus_message_close_container(reply);
}

static int unit_prop_x(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_append(reply, "x", INT64_C(-1));
}

static int unit_prop_exit_status_set(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        int r;

        r = sd_bus_message_open_container(reply, 'r', "aiai");
        if (r < 0)
                return r;
        r = sd_bus_message_append(reply, "aiai", 0, 0);
        if (r < 0)
                return r;
        return sd_bus_message_close_container(reply);
}

static DependencyKind dependency_kind_from_property(const char *property) {
        static const struct {
                const char *name;
                DependencyKind kind;
        } table[] = {
                { "Requires", DEP_REQUIRES },
                { "Wants", DEP_WANTS },
                { "BindsTo", DEP_BINDS_TO },
                { "PartOf", DEP_PART_OF },
                { "Conflicts", DEP_CONFLICTS },
                { "Before", DEP_BEFORE },
                { "After", DEP_AFTER },
        };
        for (size_t i = 0; i < ELEMENTSOF(table); i++)
                if (streq(property, table[i].name))
                        return table[i].kind;
        return _DEP_INVALID;
}

static int unit_prop_dependencies(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        DependencyKind k = dependency_kind_from_property(property);
        _cleanup_strv_free_ char **deps = NULL;
        int r;

        if (k >= 0)
                deps = unit_dependencies(u, k);
        if (STR_IN_SET(property, "Before", "After", "ConsistsOf", "RequiredBy", "WantedBy", "BoundBy", "ConflictedBy",
                            "UpheldBy", "RequisiteOf", "OnFailureOf", "OnSuccessOf",
                            "ReloadPropagatedFrom", "StopPropagatedFrom")) {
                /* inverse dependencies */
                static const struct {
                        const char *name;
                        DependencyKind kind;
                } inverse[] = {
                        { "Before", DEP_AFTER },
                        { "After", DEP_BEFORE },
                        { "ConsistsOf", DEP_PART_OF },
                        { "RequiredBy", DEP_REQUIRES },
                        { "WantedBy", DEP_WANTS },
                        { "BoundBy", DEP_BINDS_TO },
                        { "ConflictedBy", DEP_CONFLICTS },
                        { "RequisiteOf", DEP_REQUIRES },
                        { "ReloadPropagatedFrom", DEP_PART_OF },
                        { "StopPropagatedFrom", DEP_PART_OF },
                };
                for (size_t i = 0; i < ELEMENTSOF(inverse); i++)
                        if (streq(property, inverse[i].name)) {
                                for (Unit *other = u->manager->units; other; other = other->next)
                                        for (Dependency *d = other->dependencies; d; d = d->next)
                                                if (d->kind == inverse[i].kind && manager_get_unit(u->manager, d->name) == u) {
                                                        if (!strv_contains(deps, other->name) && strv_extend(&deps, other->name) < 0)
                                                                return -ENOMEM;
                                                        break;
                                                }
                                break;
                        }
        } else if (streq(property, "Triggers")) {
                if (u->type == UNIT_SOCKET && u->socket_service)
                        (void) strv_extend(&deps, u->socket_service);
                else if (u->type == UNIT_TIMER && u->timer_unit)
                        (void) strv_extend(&deps, u->timer_unit);
                else if (u->type == UNIT_PATH && u->path_unit)
                        (void) strv_extend(&deps, u->path_unit);
        } else if (streq(property, "TriggeredBy")) {
                for (Unit *other = u->manager->units; other; other = other->next) {
                        if (other->type == UNIT_SOCKET && streq_ptr(other->socket_service, u->name))
                                (void) strv_extend(&deps, other->name);
                        else if (other->type == UNIT_TIMER && streq_ptr(other->timer_unit, u->name))
                                (void) strv_extend(&deps, other->name);
                        else if (other->type == UNIT_PATH && streq_ptr(other->path_unit, u->name))
                                (void) strv_extend(&deps, other->name);
                }
        }

        r = append_strv(reply, deps);
        return r;
}

static int unit_prop_timestamp(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        const dual_timestamp *ts;

        if (startswith(property, "ActiveEnterTimestamp"))
                ts = &u->active_enter;
        else if (startswith(property, "InactiveEnterTimestamp"))
                ts = &u->inactive_enter;
        else if (startswith(property, "InactiveExitTimestamp"))
                ts = &u->inactive_exit;
        else if (startswith(property, "ActiveExitTimestamp"))
                ts = &u->active_exit;
        else
                ts = &u->state_change;
        return sd_bus_message_append(reply, "t", endswith(property, "Monotonic") ? ts->monotonic : ts->realtime);
}

static int unit_prop_can(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        bool b;

        if (streq(property, "CanStart"))
                b = u->load_state == UNIT_LOADED && !u->refuse_manual_start;
        else if (streq(property, "CanStop"))
                b = (u->load_state == UNIT_LOADED || u->active_state != UNIT_INACTIVE) && !u->refuse_manual_stop;
        else if (streq(property, "CanReload"))
                b = u->load_state == UNIT_LOADED && !!u->commands[PHASE_RELOAD];
        else
                b = false;
        return sd_bus_message_append(reply, "b", b);
}

static int unit_prop_bool(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        bool b = false;

        if (streq(property, "RemainAfterExit"))
                b = u->remain_after_exit;
        else if (streq(property, "RefuseManualStart"))
                b = u->refuse_manual_start;
        else if (streq(property, "RefuseManualStop"))
                b = u->refuse_manual_stop;
        else if (streq(property, "DefaultDependencies"))
                b = u->default_dependencies;
        else if (streq(property, "NeedDaemonReload"))
                b = unit_needs_reload(u);
        else if (streq(property, "ConditionResult") || streq(property, "AssertResult"))
                b = streq(property, "AssertResult") ? true : u->condition_result;
        else if (streq(property, "GuessMainPID"))
                b = true;
        else if (streq(property, "Accept"))
                b = u->accept;
        else if (streq(property, "RemoveOnStop"))
                b = u->remove_on_stop;
        else if (streq(property, "Writable"))
                b = false;
        else if (streq(property, "Persistent"))
                b = u->timer_persistent;
        else if (streq(property, "RemainAfterElapse"))
                b = u->timer_remain_after_elapse;
        else if (streq(property, "MakeDirectory"))
                b = u->path_make_directory;
        else if (streq(property, "Transient"))
                b = u->transient;
        else if (streq(property, "SendSIGKILL"))
                b = u->send_sigkill;
        else if (streq(property, "SendSIGHUP"))
                b = u->send_sighup;
        else if (streq(property, "SameProcessGroup"))
                b = u->same_pgrp;
        return sd_bus_message_append(reply, "b", b);
}

static int unit_prop_u(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        uint32_t v = 0;

        if (streq(property, "ExecMainPID"))
                v = u->exec_main_pid;
        else if (streq(property, "MainPID"))
                v = u->main_pid > 0 ? (uint32_t) u->main_pid : 0;
        else if (streq(property, "ControlPID"))
                v = u->control_pid > 0 ? (uint32_t) u->control_pid : 0;
        else if (streq(property, "NRestarts"))
                v = u->n_restarts;
        else if (streq(property, "StartLimitBurst"))
                v = u->restart_burst;
        else if (streq(property, "Backlog"))
                v = u->backlog;
        else if (streq(property, "SocketMode"))
                v = u->socket_mode;
        else if (streq(property, "DirectoryMode"))
                v = u->type == UNIT_PATH ? u->path_directory_mode : 0755;
        else if (streq(property, "NAccepted"))
                v = u->n_accepted;
        else if (streq(property, "NConnections"))
                v = u->n_connections;
        else if (streq(property, "NRefused"))
                v = u->n_refused;
        else if (streq(property, "MaxConnections"))
                v = 64;
        else if (streq(property, "TriggerLimitBurst"))
                v = 20;
        else if (streq(property, "PollLimitBurst"))
                v = 150;
        else if (STR_IN_SET(property, "UID", "GID"))
                v = UID_INVALID;
        return sd_bus_message_append(reply, "u", v);
}

/* property_get_uid()/property_get_gid() in the pinned src/core/dbus-service.c:
 * the configured User=/Group= resolved through passwd, UINT32_MAX if unset. */
static int unit_prop_identity_u(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        uint32_t v = UID_INVALID;
        const char *name = streq(property, "UID") ? u->user : u->group;

        if (!isempty(name)) {
                uid_t uid;
                if (parse_uid(name, &uid) >= 0)
                        v = uid;
                else if (streq(property, "UID")) {
                        _cleanup_free_ struct passwd *pw = NULL;
                        (void) lite_getpwnam(name, &pw);
                        if (pw)
                                v = pw->pw_uid;
                } else {
                        _cleanup_free_ struct group *gr = NULL;
                        (void) lite_getgrnam(name, &gr);
                        if (gr)
                                v = gr->gr_gid;
                }
        }
        return sd_bus_message_append(reply, "u", v);
}

static int unit_prop_i(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int32_t v = 0;

        if (streq(property, "ExecMainCode"))
                v = u->exit_code;
        else if (streq(property, "ExecMainStatus"))
                v = u->exit_status;
        else if (streq(property, "ReloadSignal"))
                v = SIGHUP;
        else if (streq(property, "KillSignal"))
                v = u->kill_signal;
        else if (streq(property, "RestartKillSignal"))
                v = u->restart_kill_signal > 0 ? u->restart_kill_signal : u->kill_signal;
        else if (streq(property, "FinalKillSignal"))
                v = u->final_kill_signal;
        else if (streq(property, "WatchdogSignal"))
                v = SIGABRT;
        else if (streq(property, "SocketProtocol"))
                v = 0;
        else if (streq(property, "Priority") || streq(property, "IPTOS") || streq(property, "IPTTL") ||
                 streq(property, "Mark"))
                v = -1;
        return sd_bus_message_append(reply, "i", v);
}

static int unit_prop_t(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        uint64_t v = 0;

        if (streq(property, "TimeoutStartUSec"))
                v = u->timeout_start_usec;
        else if (streq(property, "TimeoutStopUSec") || streq(property, "TimeoutAbortUSec"))
                v = u->timeout_stop_usec;
        else if (streq(property, "RestartUSec") || streq(property, "RestartUSecNext"))
                v = u->restart_usec;
        else if (streq(property, "StartLimitIntervalUSec"))
                v = u->restart_interval_usec;
        else if (streq(property, "ExecMainStartTimestamp"))
                v = u->start_timestamp;
        else if (streq(property, "ExecMainStartTimestampMonotonic"))
                v = u->start_timestamp_monotonic;
        else if (streq(property, "ExecMainExitTimestamp"))
                v = u->exit_timestamp;
        else if (streq(property, "ExecMainExitTimestampMonotonic"))
                v = u->exit_timestamp_monotonic;
        else if (STR_IN_SET(property, "RuntimeMaxUSec", "WatchdogUSec", "RuntimeRandomizedExtraUSec",
                            "RestartMaxDelayUSec", "ExecMainHandoffTimestamp",
                            "ExecMainHandoffTimestampMonotonic", "ConditionTimestamp",
                            "ConditionTimestampMonotonic", "AssertTimestamp", "AssertTimestampMonotonic",
                            "JobTimeoutUSec", "JobRunningTimeoutUSec", "TimeoutUSec",
                            "KeepAliveTimeUSec", "KeepAliveIntervalUSec", "DeferAcceptUSec",
                            "TriggerLimitIntervalUSec", "PollLimitIntervalUSec", "DeferTriggerUSec"))
                v = 0;
        else if (streq(property, "NextElapseUSecRealtime"))
                v = u->next_elapse_real ?: UINT64_MAX;
        else if (streq(property, "NextElapseUSecMonotonic"))
                v = u->next_elapse_monotonic ?: UINT64_MAX;
        else if (streq(property, "LastTriggerUSec"))
                v = u->last_trigger_real;
        else if (streq(property, "LastTriggerUSecMonotonic"))
                v = u->last_trigger_monotonic;
        else if (streq(property, "AccuracyUSec"))
                v = u->timer_accuracy_usec;
        else if (streq(property, "RandomizedDelayUSec"))
                v = u->timer_random_usec;
        else if (STR_IN_SET(property, "MemoryCurrent", "MemoryPeak", "MemorySwapCurrent",
                            "MemorySwapPeak", "MemoryZSwapCurrent", "MemoryAvailable",
                            "TasksCurrent", "CPUUsageNSec", "IPIngressBytes", "IPIngressPackets",
                            "IPEgressBytes", "IPEgressPackets", "IOReadBytes", "IOReadOperations",
                            "IOWriteBytes", "IOWriteOperations", "EffectiveMemoryMax",
                            "EffectiveMemoryHigh", "EffectiveTasksMax", "ControlGroupId",
                            "MemoryMin", "MemoryLow", "MemoryHigh", "MemoryMax", "MemorySwapMax",
                            "MemoryZSwapMax", "MemoryLimit", "StartupMemoryLow", "StartupMemoryHigh",
                            "StartupMemoryMax", "StartupMemorySwapMax", "StartupMemoryZSwapMax",
                            "DefaultMemoryMin", "DefaultMemoryLow", "DefaultStartupMemoryLow",
                            "TasksMax", "ReceiveBuffer", "SendBuffer", "FixedRandomDelay"))
                v = UINT64_MAX;
        return sd_bus_message_append(reply, "t", v);
}

static int unit_prop_environment(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        return append_strv(reply, u->environment);
}

static int unit_prop_environment_files(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = sd_bus_message_open_container(reply, 'a', "(sb)");
        if (r < 0)
                return r;
        STRV_FOREACH(fn, u->environment_files) {
                const char *p = *fn;
                bool optional = p[0] == '-';
                if (optional)
                        p++;
                r = sd_bus_message_append(reply, "(sb)", p, optional);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

static int unit_prop_documentation(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        return append_strv(reply, u->documentation);
}

static int unit_prop_dropins(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        return append_strv(reply, u->dropin_paths);
}

static int unit_prop_control_group(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        _cleanup_free_ char *cg = NULL;

        /* Synthetic cgroup path: no real cgroup is managed. */
        cg = strjoin("/system.slice/", u->name);
        if (!cg)
                return -ENOMEM;
        return sd_bus_message_append(reply, "s", cg);
}

static CommandPhase exec_phase_from_property(const char *property) {
        static const struct {
                const char *name;
                CommandPhase phase;
        } table[] = {
                { "ExecCondition", PHASE_CONDITION },
                { "ExecStartPre", PHASE_START_PRE },
                { "ExecStart", PHASE_START },
                { "ExecStartPost", PHASE_START_POST },
                { "ExecReload", PHASE_RELOAD },
                { "ExecStop", PHASE_STOP },
                { "ExecStopPost", PHASE_STOP_POST },
        };
        for (size_t i = 0; i < ELEMENTSOF(table); i++)
                if (streq(property, table[i].name) ||
                    (endswith(property, "Ex") && startswith(property, table[i].name) &&
                     streq(property + strlen(table[i].name), "Ex")))
                        return table[i].phase;
        return _PHASE_INVALID;
}

static int unit_prop_exec(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        CommandPhase phase = exec_phase_from_property(property);
        bool ex = endswith(property, "Ex");
        int r;

        r = sd_bus_message_open_container(reply, 'a', ex ? "(sasasttttuii)" : "(sasbttttuii)");
        if (r < 0)
                return r;
        if (phase >= 0)
                for (Command *c = u->commands[phase]; c; c = c->next) {
                        r = sd_bus_message_open_container(reply, 'r', ex ? "sasasttttuii" : "sasbttttuii");
                        if (r < 0)
                                return r;
                        r = sd_bus_message_append(reply, "s", c->path);
                        if (r < 0)
                                return r;
                        r = append_strv(reply, c->argv);
                        if (r < 0)
                                return r;
                        if (ex) {
                                _cleanup_strv_free_ char **flags = NULL;
                                if (c->ignore_failure && strv_extend(&flags, "ignore-failure") < 0)
                                        return -ENOMEM;
                                if (c->no_env_expand && strv_extend(&flags, "no-env-expand") < 0)
                                        return -ENOMEM;
                                r = append_strv(reply, flags);
                        } else
                                r = sd_bus_message_append(reply, "b", c->ignore_failure);
                        if (r < 0)
                                return r;
                        r = sd_bus_message_append(reply, "ttttuii",
                                                  c->started.realtime, c->started.monotonic,
                                                  c->exited.realtime, c->exited.monotonic,
                                                  (uint32_t) c->pid, c->code, c->status);
                        if (r < 0)
                                return r;
                        r = sd_bus_message_close_container(reply);
                        if (r < 0)
                                return r;
                }
        return sd_bus_message_close_container(reply);
}

static int unit_prop_listen(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = sd_bus_message_open_container(reply, 'a', "(ss)");
        if (r < 0)
                return r;
        for (SocketListen *s = u->listen; s; s = s->next) {
                r = sd_bus_message_append(reply, "(ss)", s->kind, s->address);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

static int unit_prop_empty_as(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return append_empty_strv(reply);
}

PROP_GETTER(unit_prop_timer_unit, u->timer_unit)
PROP_GETTER(unit_prop_path_unit, u->path_unit)

static int unit_prop_timers_monotonic(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = sd_bus_message_open_container(reply, 'a', "(stt)");
        if (r < 0)
                return r;
        for (TimerSpec *t = u->timers; t; t = t->next) {
                if (t->calendar)
                        continue;
                const char *suffix = endswith(t->kind, "Sec");
                _cleanup_free_ char *name = suffix ? strndup(t->kind, suffix - t->kind) : NULL;
                if (!name || !strextend(&name, "USec"))
                        return -ENOMEM;
                r = sd_bus_message_append(reply, "(stt)", name, t->usec, t->elapse);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

static int unit_prop_timers_calendar(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = sd_bus_message_open_container(reply, 'a', "(sst)");
        if (r < 0)
                return r;
        for (TimerSpec *t = u->timers; t; t = t->next) {
                if (!t->calendar)
                        continue;
                r = sd_bus_message_append(reply, "(sst)", t->kind, t->value, t->elapse);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

static int unit_prop_paths(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = sd_bus_message_open_container(reply, 'a', "(ss)");
        if (r < 0)
                return r;
        for (PathSpec *p = u->paths; p; p = p->next) {
                r = sd_bus_message_append(reply, "(ss)", p->kind, p->path);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_close_container(reply);
}

static int unit_prop_empty_s(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_append(reply, "s", "");
}

static int unit_prop_const_s(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        const char *v = "";
        if (streq(property, "FreezerState"))
                v = "running";
        else if (streq(property, "UnitFilePreset"))
                v = "disabled";
        else if (streq(property, "CollectMode")) {
                Unit *u = ASSERT_PTR(userdata);
                v = u->collect_inactive_or_failed ? "inactive-or-failed" : "inactive";
        } else if (streq(property, "OnSuccessJobMode") || streq(property, "OnFailureJobMode"))
                v = "fail";
        else if (streq(property, "JobTimeoutAction"))
                v = "none";
        else if (streq(property, "StartLimitAction") || streq(property, "FailureAction") ||
                 streq(property, "SuccessAction"))
                v = "none";
        else if (streq(property, "ExitType"))
                v = "main";
        else if (streq(property, "RestartMode"))
                v = "normal";
        else if (streq(property, "TimeoutStartFailureMode") || streq(property, "TimeoutStopFailureMode"))
                v = "terminate";
        else if (streq(property, "FileDescriptorStorePreserve"))
                v = "no";
        else if (streq(property, "OOMPolicy"))
                v = "stop";
        else if (streq(property, "BindIPv6Only"))
                v = "default";
        else if (streq(property, "Timestamping"))
                v = "off";
        else if (streq(property, "ReloadResult"))
                v = ((Unit*) userdata)->reload_result ?: "success";
        else if (streq(property, "Result") ||
                 streq(property, "CleanResult") || streq(property, "LiveMountResult")) {
                Unit *u = ASSERT_PTR(userdata);
                v = u->result ?: "success";
        } else if (streq(property, "Slice"))
                v = "system.slice";
        return sd_bus_message_append(reply, "s", v);
}

static int unit_prop_bus_name(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Unit *u = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "s", strempty(u->bus_name));
}

/* --- unit methods ----------------------------------------------------------- */

static int unit_find(
                sd_bus *bus _unused_,
                const char *path,
                const char *interface _unused_,
                void *userdata,
                void **found,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        _cleanup_free_ char *name = NULL;
        Unit *u;
        int r;

        r = unit_name_from_dbus_path(path, &name);
        if (r < 0)
                return 0;
        /* find_unit() in the pinned src/core/dbus.c always loads through
         * manager_load_unit_from_dbus_path(): a name without a fragment is a
         * not-found stub whose properties (LoadState/LoadError) are readable. */
        u = manager_load_unit(m, name);
        if (!u)
                return 0;
        *found = u;
        return 1;
}

/* Type-specific interfaces only answer for units of that type, mirroring
 * bus_unit_interface_find() in the vendored src/core/dbus.c. */
static int unit_find_service(
                sd_bus *bus,
                const char *path,
                const char *interface,
                void *userdata,
                void **found,
                sd_bus_error *error) {

        int r = unit_find(bus, path, interface, userdata, found, error);
        if (r <= 0)
                return r;
        Unit *u = *found;
        if (u->type != UNIT_SERVICE) {
                *found = NULL;
                return 0;
        }
        return 1;
}

static int unit_find_target(
                sd_bus *bus,
                const char *path,
                const char *interface,
                void *userdata,
                void **found,
                sd_bus_error *error) {

        int r = unit_find(bus, path, interface, userdata, found, error);
        if (r <= 0)
                return r;
        Unit *u = *found;
        if (u->type != UNIT_TARGET) {
                *found = NULL;
                return 0;
        }
        return 1;
}

static int unit_find_socket(
                sd_bus *bus,
                const char *path,
                const char *interface,
                void *userdata,
                void **found,
                sd_bus_error *error) {

        int r = unit_find(bus, path, interface, userdata, found, error);
        if (r <= 0)
                return r;
        Unit *u = *found;
        if (u->type != UNIT_SOCKET) {
                *found = NULL;
                return 0;
        }
        return 1;
}

static int unit_find_timer(
                sd_bus *bus,
                const char *path,
                const char *interface,
                void *userdata,
                void **found,
                sd_bus_error *error) {

        int r = unit_find(bus, path, interface, userdata, found, error);
        if (r <= 0)
                return r;
        Unit *u = *found;
        if (u->type != UNIT_TIMER) {
                *found = NULL;
                return 0;
        }
        return 1;
}

static int unit_find_path(
                sd_bus *bus,
                const char *path,
                const char *interface,
                void *userdata,
                void **found,
                sd_bus_error *error) {

        int r = unit_find(bus, path, interface, userdata, found, error);
        if (r <= 0)
                return r;
        Unit *u = *found;
        if (u->type != UNIT_PATH) {
                *found = NULL;
                return 0;
        }
        return 1;
}

static int unit_method_start_generic(
                sd_bus_message *message,
                Unit *u,
                JobKind kind,
                sd_bus_error *error) {

        const char *mode;
        Job *j;
        int r;

        r = sd_bus_message_read(message, "s", &mode);
        if (r < 0)
                return r;
        if (!STR_IN_SET(mode, "replace", "fail", "replace-irreversibly", "isolate",
                        "ignore-dependencies", "ignore-requirements", "triggering"))
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Job mode %s is invalid.", mode);

        if (IN_SET(kind, JOB_RELOAD_OR_RESTART, JOB_RELOAD_OR_TRY_RESTART)) {
                if (u->active_state == UNIT_ACTIVE && u->commands[PHASE_RELOAD])
                        kind = JOB_RELOAD;
                else
                        kind = kind == JOB_RELOAD_OR_RESTART ? JOB_RESTART : JOB_TRY_RESTART;
        }

        /* bus_unit_queue_job_one(): stopping an unloaded unit is NoSuchUnit;
         * every other job validates the load state (UnitMasked etc.). */
        if (kind == JOB_STOP && u->load_state != UNIT_LOADED && u->active_state == UNIT_INACTIVE)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", u->name);
        if (kind != JOB_STOP) {
                r = unit_validate_load_state(u, error);
                if (r < 0)
                        return r;
        }
        /* unit_job_is_applicable() in the pinned src/core/unit.c: reload
         * requires ExecReload=; the client must get an immediate error
         * instead of a job that can never complete. */
        if (kind == JOB_RELOAD && !u->commands[PHASE_RELOAD])
                return sd_bus_error_setf(error, BUS_ERROR_JOB_TYPE_NOT_APPLICABLE,
                                         "Job type reload is not applicable for unit %s.", u->name);
        if ((kind == JOB_START && u->refuse_manual_start) ||
            (kind == JOB_STOP && u->refuse_manual_stop) ||
            (IN_SET(kind, JOB_RESTART, JOB_TRY_RESTART) && (u->refuse_manual_start || u->refuse_manual_stop)))
                return sd_bus_error_setf(error, BUS_ERROR_ONLY_BY_DEPENDENCY,
                                         "Operation refused, unit %s may be requested by dependency only.", u->name);

        j = manager_enqueue_job(u->manager, u, kind);
        if (!j)
                return -ENOMEM;
        /* Only queue here: applying the job may fork children or complete
         * other jobs synchronously, which must not re-enter the event loop
         * from inside this bus callback. The daemon loop dispatches it. */
        manager_queue_job(u->manager, j);
        return sd_bus_reply_method_return(message, "o", j->path);
}

static int unit_method_start(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_START, error);
}
static int unit_method_stop(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_STOP, error);
}
static int unit_method_reload(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_RELOAD, error);
}
static int unit_method_reload_or_restart(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_RELOAD_OR_RESTART, error);
}
static int unit_method_restart(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_RESTART, error);
}
static int unit_method_reload_or_try_restart(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_RELOAD_OR_TRY_RESTART, error);
}
static int unit_method_try_restart(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return unit_method_start_generic(message, userdata, JOB_TRY_RESTART, error);
}

static void unit_reset_failed(Unit *u) {
        u->n_restarts = 0;
        u->restart_window_start = 0;
        u->n_starts = 0;
        (void) unit_save_state(u);
        if (u->active_state == UNIT_FAILED) {
                unit_set_result(u, "success");
                unit_set_state(u, UNIT_INACTIVE, "dead");
        }
}

static int unit_method_reset_failed(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        unit_reset_failed(ASSERT_PTR(userdata));
        return sd_bus_reply_method_return(message, NULL);
}

static int unit_method_ref(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = bus_unit_add_ref(u, message);
        if (r < 0)
                return sd_bus_error_set_errnof(error, r, "Failed to reference unit: %m");
        return sd_bus_reply_method_return(message, NULL);
}

static int unit_method_unref(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Unit *u = ASSERT_PTR(userdata);
        int r;

        r = bus_unit_remove_ref(u, message);
        if (r < 0)
                return sd_bus_error_set_errnof(error, r, "Failed to unreference unit: %m");
        return sd_bus_reply_method_return(message, NULL);
}

static int unit_method_kill(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Unit *u = ASSERT_PTR(userdata);
        const char *whom;
        int32_t signo;
        KillWhom w;
        int r;

        /* bus_unit_method_kill() in the pinned src/core/dbus-unit.c: an
         * empty whom means "all"; *-fail variants surface NoSuchProcess. */
        r = sd_bus_message_read(message, "si", &whom, &signo);
        if (r < 0)
                return r;
        if (isempty(whom))
                w = KILL_ALL;
        else {
                w = kill_whom_from_string(whom);
                if (w < 0)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid whom argument: %s", whom);
        }
        if (!SIGNAL_VALID(signo))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Signal number out of range.");
        r = unit_kill(u, w, signo, error);
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

static int unit_method_get_processes(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Unit *u = ASSERT_PTR(userdata);
        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
        int r;

        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                return r;
        r = sd_bus_message_open_container(reply, 'a', "(sus)");
        if (r < 0)
                return r;
        if (u->main_pid > 0) {
                _cleanup_free_ char *cg = strjoin("/system.slice/", u->name);
                r = sd_bus_message_append(reply, "(sus)", cg ?: "", (uint32_t) u->main_pid, "");
                if (r < 0)
                        return r;
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                return r;
        return sd_bus_send(NULL, reply, NULL);
}

/* --- manager methods --------------------------------------------------------- */

static int reply_unit_info(sd_bus_message *reply, Unit *u) {
        return sd_bus_message_append(
                        reply, "(ssssssouso)",
                        u->name,
                        u->description ?: u->name,
                        unit_load_state_to_string(u->load_state),
                        unit_active_state_to_string(u->active_state),
                        u->substate ?: "dead",
                        "",
                        u->bus_path,
                        u->job && !u->job->finished ? u->job->id : 0,
                        u->job && !u->job->finished ? job_kind_to_string(u->job->kind) : "",
                        u->job && !u->job->finished ? u->job->path : "/");
}

static int method_get_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_get_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", name);
        return sd_bus_reply_method_return(message, "o", u->bus_path);
}

static int method_load_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_load_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name %s.", name);
        return sd_bus_reply_method_return(message, "o", u->bus_path);
}

static int method_start_unit_generic(
                sd_bus_message *message,
                Manager *m,
                JobKind kind,
                sd_bus_error *error) {

        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_load_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name %s.", name);
        return unit_method_start_generic(message, u, kind, error);
}

static int method_start_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_START, error);
}
static int method_stop_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_STOP, error);
}
static int method_reload_or_restart_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_RELOAD_OR_RESTART, error);
}
static int method_restart_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_RESTART, error);
}
static int method_reload_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_RELOAD, error);
}
static int method_reload_or_try_restart_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_RELOAD_OR_TRY_RESTART, error);
}
static int method_try_restart_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_start_unit_generic(message, userdata, JOB_TRY_RESTART, error);
}

static int method_list_units_generic(
                sd_bus_message *message,
                Manager *m,
                char **states,
                char **patterns,
                sd_bus_error *error _unused_) {

        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
        int r;

        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                return r;
        r = sd_bus_message_open_container(reply, 'a', "(ssssssouso)");
        if (r < 0)
                return r;
        for (Unit *u = m->units; u; u = u->next) {
                /* A previous negative lookup may now be an alias. */
                if (manager_get_unit(m, u->name) != u)
                        continue;
                if (!strv_isempty(states) &&
                    !strv_contains(states, unit_active_state_to_string(u->active_state)) &&
                    !strv_contains(states, unit_load_state_to_string(u->load_state)) &&
                    !strv_contains(states, u->substate))
                        continue;
                if (!strv_isempty(patterns)) {
                        bool match = false;
                        STRV_FOREACH(p, patterns)
                                if (string_is_glob(*p) ? fnmatch(*p, u->name, 0) == 0 : streq(*p, u->name)) {
                                        match = true;
                                        break;
                                }
                        if (!match)
                                continue;
                }
                r = reply_unit_info(reply, u);
                if (r < 0)
                        return r;
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                return r;
        return sd_bus_send(NULL, reply, NULL);
}

static int method_list_units(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_list_units_generic(message, userdata, NULL, NULL, error);
}

static int method_list_units_filtered(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        _cleanup_strv_free_ char **states = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &states);
        if (r < 0)
                return r;
        return method_list_units_generic(message, userdata, states, NULL, error);
}

static int method_list_units_by_patterns(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        _cleanup_strv_free_ char **states = NULL, **patterns = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &states);
        if (r < 0)
                return r;
        r = sd_bus_message_read_strv(message, &patterns);
        if (r < 0)
                return r;
        return method_list_units_generic(message, userdata, states, patterns, error);
}

static int method_list_units_by_names(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_strv_free_ char **names = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &names);
        if (r < 0)
                return r;
        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;

        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                return r;
        r = sd_bus_message_open_container(reply, 'a', "(ssssssouso)");
        if (r < 0)
                return r;
        STRV_FOREACH(n, names) {
                Unit *u = manager_load_unit(m, *n);
                if (!u)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name %s", *n);
                r = reply_unit_info(reply, u);
                if (r < 0)
                        return r;
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                return r;
        return sd_bus_send(NULL, reply, NULL);
}

static int method_list_unit_files_generic(
                sd_bus_message *message,
                Manager *m,
                char **states,
                char **patterns,
                sd_bus_error *error _unused_) {

        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
        _cleanup_set_free_ Set *seen = NULL;
        int r;

        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                return r;
        r = sd_bus_message_open_container(reply, 'a', "(ss)");
        if (r < 0)
                return r;
        STRV_FOREACH(dir, m->unit_paths) {
                _cleanup_closedir_ DIR *d = opendir(*dir);

                if (!d)
                        continue;
                FOREACH_DIRENT(de, d, break) {
                        _cleanup_free_ char *state = NULL, *full = NULL;
                        Unit *u;

                        if (!unit_name_is_valid(de->d_name, UNIT_NAME_ANY))
                                continue;
                        if (set_contains(seen, de->d_name))
                                continue;
                        full = path_join(*dir, de->d_name);
                        if (!full)
                                return -ENOMEM;
                        u = manager_load_unit(m, de->d_name);
                        if (!u)
                                continue;
                        (void) unit_file_state(u, &state);
                        if (!strv_isempty(states) && !strv_contains(states, state ?: ""))
                                continue;
                        if (!strv_isempty(patterns)) {
                                bool match = false;
                                STRV_FOREACH(p, patterns)
                                        if (string_is_glob(*p) ? fnmatch(*p, de->d_name, 0) == 0 :
                                                                 streq(*p, de->d_name)) {
                                                match = true;
                                                break;
                                        }
                                if (!match)
                                        continue;
                        }
                        if (set_put_strdup(&seen, de->d_name) < 0)
                                return -ENOMEM;
                        r = sd_bus_message_append(reply, "(ss)", full, state ?: "unknown");
                        if (r < 0)
                                return r;
                }
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                return r;
        return sd_bus_send(NULL, reply, NULL);
}

static int method_list_unit_files(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_list_unit_files_generic(message, userdata, NULL, NULL, error);
}

static int method_list_unit_files_by_patterns(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        _cleanup_strv_free_ char **states = NULL, **patterns = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &states);
        if (r < 0)
                return r;
        r = sd_bus_message_read_strv(message, &patterns);
        if (r < 0)
                return r;
        return method_list_unit_files_generic(message, userdata, states, patterns, error);
}

static int method_get_unit_file_state(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_free_ char *state = NULL, *base = NULL;
        const char *file;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &file);
        if (r < 0)
                return r;
        r = path_extract_filename(file, &base);
        if (r < 0)
                base = strdup(file);
        u = manager_load_unit(m, base ?: file);
        if (!u)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not found.", file);
        (void) unit_file_state(u, &state);
        return sd_bus_reply_method_return(message, "s", state ?: "");
}

static int method_get_unit_processes(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_load_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", name);
        return unit_method_get_processes(message, u, error);
}

static int method_subscribe(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        BusContext *c = m->bus;
        int r;

        if (c && sd_bus_message_get_bus(message) == c->api_bus) {
                if (!c->subscribed) {
                        r = sd_bus_track_new(c->api_bus, &c->subscribed, NULL, NULL);
                        if (r < 0)
                                return r;
                }
                r = sd_bus_track_add_sender(c->subscribed, message);
                if (r < 0)
                        return r;
                if (r == 0)
                        return sd_bus_error_set(error, BUS_ERROR_ALREADY_SUBSCRIBED,
                                                "Client is already subscribed.");
        }
        return sd_bus_reply_method_return(message, NULL);
}

static int method_unsubscribe(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        BusContext *c = m->bus;
        int r;

        if (c && c->subscribed && sd_bus_message_get_bus(message) == c->api_bus) {
                r = sd_bus_track_remove_sender(c->subscribed, message);
                if (r < 0)
                        return r;
                if (r == 0)
                        return sd_bus_error_set(error, BUS_ERROR_ALREADY_SUBSCRIBED,
                                                "Client is not subscribed.");
        }
        return sd_bus_reply_method_return(message, NULL);
}

static int method_reload(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Manager *m = ASSERT_PTR(userdata);
        int r;

        r = manager_reload(m);
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

static int method_get_default_target(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_free_ char *target = find_default_target(m);
        if (!target)
                return -ENOMEM;
        return sd_bus_reply_method_return(message, "s", target);
}

/* --- manager environment block ----------------------------------------------
 * method_set_environment()/method_unset_environment()/
 * method_unset_and_set_environment() in the pinned src/core/dbus-manager.c.
 * The block is passed to services spawned afterwards (manager.c
 * unit_build_environment) and reported by the Environment property. */

static int method_set_environment(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_strv_free_ char **plus = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &plus);
        if (r < 0)
                return r;
        if (!strv_env_is_valid(plus))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid environment assignments");
        r = manager_environment_modify(m, NULL, plus);
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

static int method_unset_environment(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_strv_free_ char **minus = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &minus);
        if (r < 0)
                return r;
        if (!strv_env_name_or_assignment_is_valid(minus))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS,
                                        "Invalid environment variable names or assignments");
        r = manager_environment_modify(m, minus, NULL);
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

static int method_unset_and_set_environment(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_strv_free_ char **minus = NULL, **plus = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &minus);
        if (r < 0)
                return r;
        r = sd_bus_message_read_strv(message, &plus);
        if (r < 0)
                return r;
        if (!strv_env_name_or_assignment_is_valid(minus))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS,
                                        "Invalid environment variable names or assignments");
        if (!strv_env_is_valid(plus))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid environment assignments");
        r = manager_environment_modify(m, minus, plus);
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

static int method_set_activation_environment(
                sd_bus_message *message,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        int r;

        /* No activation is performed by the manager itself; accept and
         * discard so the broker's forwarding call does not fail. */
        r = sd_bus_message_skip(message, "a{ss}");
        if (r < 0)
                return r;
        return sd_bus_reply_method_return(message, NULL);
}

/* --- transient units ----------------------------------------------------------
 * StartTransientUnit: method_start_transient_unit()/transient_unit_from_message()
 * in the pinned src/core/dbus-manager.c, bus_unit_set_properties() in
 * dbus-unit.c and the per-type setters in dbus-service.c/dbus-execute.c.
 * Properties are validated in a first pass (sd_bus_message_rewind) and
 * applied in a second, so an invalid property leaves no unit behind. */

/* ignore_setting() in config.c: one warning per unsupported setting. */
static void transient_warn_ignored(const char *name) {
        static Set *warned = NULL;

        if (set_contains(warned, name))
                return;
        if (set_put_strdup(&warned, name) < 0)
                return;
        log_warning("Transient property %s is outside systemd-lite's scope; ignoring.", name);
}

static bool transient_collect_mode_valid(const char *s) {
        return STR_IN_SET(s, "inactive", "inactive-or-failed");
}

static void command_append(Command **list, Command *c) {
        while (*list)
                list = &(*list)->next;
        *list = c;
}

DEFINE_TRIVIAL_CLEANUP_FUNC(Command*, command_free);

/* bus_set_transient_exec_command() in dbus-execute.c: a(sasb) or a(sasas);
 * an empty array resets the list. */
static int transient_set_exec(
                Unit *u,
                const char *name,
                CommandPhase phase,
                bool ex,
                sd_bus_message *message,
                bool apply,
                sd_bus_error *error) {

        _cleanup_(command_freep) Command *pending = NULL;
        size_t n = 0;
        int r;

        r = sd_bus_message_enter_container(message, 'a', ex ? "(sasas)" : "(sasb)");
        if (r < 0)
                return r;
        while ((r = sd_bus_message_enter_container(message, 'r', ex ? "sasas" : "sasb")) > 0) {
                _cleanup_strv_free_ char **argv = NULL, **opts = NULL;
                _cleanup_free_ char *path = NULL;
                const char *p;
                int b = 0;
                bool ignore = false, no_expand = false;

                r = sd_bus_message_read(message, "s", &p);
                if (r < 0)
                        return r;
                if (!path_is_absolute(p) && !filename_is_valid(p))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS,
                                                 "\"%s\" is neither a valid executable name nor an absolute path", p);
                r = sd_bus_message_read_strv(message, &argv);
                if (r < 0)
                        return r;
                if (strv_isempty(argv))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "\"%s\" argv cannot be empty", name);
                if (ex) {
                        r = sd_bus_message_read_strv(message, &opts);
                        if (r < 0)
                                return r;
                        STRV_FOREACH(o, opts) {
                                if (streq(*o, "ignore-failure"))
                                        ignore = true;
                                else if (streq(*o, "no-env-expand"))
                                        no_expand = true;
                                else if (STR_IN_SET(*o, "privileged", "no-setuid", "ambient"))
                                        transient_warn_ignored(*o);
                                else
                                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS,
                                                                 "Unknown %s flag: %s", name, *o);
                        }
                } else {
                        r = sd_bus_message_read(message, "b", &b);
                        if (r < 0)
                                return r;
                        ignore = b;
                }
                r = sd_bus_message_exit_container(message);
                if (r < 0)
                        return r;
                n++;
                if (!apply)
                        continue;

                path = strdup(p);
                if (!path)
                        return -ENOMEM;
                path_simplify(path);
                Command *c = new0(Command, 1);
                if (!c)
                        return -ENOMEM;
                *c = (Command) {
                        .path = TAKE_PTR(path),
                        .argv = TAKE_PTR(argv),
                        .ignore_failure = ignore,
                        .no_env_expand = no_expand,
                };
                command_append(&pending, c);
        }
        if (r < 0)
                return r;
        r = sd_bus_message_exit_container(message);
        if (r < 0)
                return r;
        if (apply) {
                if (n == 0)
                        u->commands[phase] = command_free(u->commands[phase]);
                else
                        command_append(&u->commands[phase], TAKE_PTR(pending));
        }
        return 1;
}

static int transient_set_strv(
                Unit *u _unused_,
                const char *name,
                char ***list,
                sd_bus_message *message,
                bool apply,
                int (*valid)(char **),
                sd_bus_error *error) {

        _cleanup_strv_free_ char **l = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &l);
        if (r < 0)
                return r;
        if (valid && !valid(l))
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid %s list.", name);
        if (apply) {
                if (strv_isempty(l))
                        *list = strv_free(*list);
                else if (strv_extend_strv(list, l, false) < 0)
                        return -ENOMEM;
        }
        return 1;
}

static int transient_env_names_valid(char **l) {
        return strv_env_name_or_assignment_is_valid(l);
}

static int transient_set_environment(Unit *u, sd_bus_message *message, bool apply, sd_bus_error *error) {
        _cleanup_strv_free_ char **l = NULL;
        int r;

        r = sd_bus_message_read_strv(message, &l);
        if (r < 0)
                return r;
        if (!strv_env_is_valid(l))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid environment block.");
        if (apply) {
                if (strv_isempty(l))
                        u->environment = strv_free(u->environment);
                else {
                        /* bus_exec_context_set_transient_property(): the values
                         * are taken verbatim; % specifiers are not expanded for
                         * transient properties (unit_write_setting only escapes
                         * them for the on-disk copy, which we do not keep). */
                        char **merged = strv_env_merge(u->environment, l);
                        if (!merged)
                                return -ENOMEM;
                        strv_free(u->environment);
                        u->environment = merged;
                }
        }
        return 1;
}

/* One (sv) entry. Returns 1 when handled, 0 for an unknown property,
 * negative on error. apply=false only validates/consumes the value. */
static int transient_set_property(
                Unit *u,
                const char *name,
                sd_bus_message *message,
                bool apply,
                bool *ret_add_ref,
                sd_bus_error *error) {

        const char *s;
        bool b;
        uint64_t t;
        uint32_t u32;
        CommandPhase phase;
        ServiceKind kind;
        int r;

        /* Unit interface (bus_unit_set_transient_property / live property) */
        if (streq(name, "Description")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (apply && free_and_strdup(&u->description, empty_to_null(s)) < 0)
                        return -ENOMEM;
                return 1;
        }
        if (STR_IN_SET(name, "Requires", "Wants", "BindsTo", "PartOf", "Conflicts", "Before", "After",
                       "Requisite", "RequiresOverridable")) {
                _cleanup_strv_free_ char **l = NULL;
                DependencyKind k = streq(name, "Requires") || streq(name, "Requisite") ||
                                   streq(name, "RequiresOverridable") ? DEP_REQUIRES :
                                   streq(name, "Wants") ? DEP_WANTS :
                                   streq(name, "BindsTo") ? DEP_BINDS_TO :
                                   streq(name, "PartOf") ? DEP_PART_OF :
                                   streq(name, "Conflicts") ? DEP_CONFLICTS :
                                   streq(name, "Before") ? DEP_BEFORE : DEP_AFTER;
                r = sd_bus_message_read_strv(message, &l);
                if (r < 0)
                        return r;
                STRV_FOREACH(n, l)
                        if (!unit_name_is_valid(*n, UNIT_NAME_ANY))
                                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name '%s'", *n);
                if (apply) {
                        if (strv_isempty(l)) {
                                Dependency **p = &u->dependencies;
                                while (*p) {
                                        if ((*p)->kind == k) {
                                                Dependency *dead = *p;
                                                *p = dead->next;
                                                free(dead->name);
                                                free(dead);
                                        } else
                                                p = &(*p)->next;
                                }
                        } else
                                STRV_FOREACH(n, l) {
                                        r = unit_add_dependency(u, k, *n);
                                        if (r < 0)
                                                return r;
                                }
                }
                return 1;
        }
        if (STR_IN_SET(name, "RefuseManualStart", "RefuseManualStop", "DefaultDependencies", "StopWhenUnneeded")) {
                r = sd_bus_message_read(message, "b", &b);
                if (r < 0)
                        return r;
                if (apply) {
                        if (streq(name, "RefuseManualStart"))
                                u->refuse_manual_start = b;
                        else if (streq(name, "RefuseManualStop"))
                                u->refuse_manual_stop = b;
                        else if (streq(name, "DefaultDependencies"))
                                u->default_dependencies = b;
                        /* StopWhenUnneeded: parsed, no automatic stop logic */
                }
                return 1;
        }
        if (streq(name, "StartLimitBurst")) {
                r = sd_bus_message_read(message, "u", &u32);
                if (r < 0)
                        return r;
                if (apply)
                        u->restart_burst = u32;
                return 1;
        }
        if (streq(name, "StartLimitIntervalUSec")) {
                r = sd_bus_message_read(message, "t", &t);
                if (r < 0)
                        return r;
                if (apply)
                        u->restart_interval_usec = t;
                return 1;
        }
        if (streq(name, "CollectMode")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!transient_collect_mode_valid(s))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid CollectMode setting: %s", s);
                if (apply)
                        u->collect_inactive_or_failed = streq(s, "inactive-or-failed");
                return 1;
        }
        if (streq(name, "AddRef")) {
                r = sd_bus_message_read(message, "b", &b);
                if (r < 0)
                        return r;
                if (apply)
                        *ret_add_ref = b;
                return 1;
        }
        if (streq(name, "Documentation"))
                return transient_set_strv(u, name, &u->documentation, message, apply, NULL, error);
        if (STR_IN_SET(name, "Slice", "SourcePath", "AllowIsolate", "IgnoreOnIsolate", "JobTimeoutUSec",
                       "JobRunningTimeoutUSec", "JobTimeoutAction", "JobTimeoutRebootArgument", "StartLimitAction",
                       "FailureAction", "SuccessAction", "FailureActionExitStatus", "SuccessActionExitStatus",
                       "RebootArgument", "OnSuccessJobMode", "OnFailureJobMode", "SurviveFinalKillSignal",
                       "Conditions", "Asserts")) {
                /* Non-goals: accepted so clients (systemd-run --slice=, --property=)
                 * do not fail; warn once per setting. */
                r = sd_bus_message_skip(message, NULL);
                if (r < 0)
                        return r;
                transient_warn_ignored(name);
                return 1;
        }

        /* Service interface (bus_service_set_transient_property) */
        if (streq(name, "Type")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (streq(s, "simple"))
                        kind = SERVICE_SIMPLE;
                else if (streq(s, "exec"))
                        kind = SERVICE_EXEC;
                else if (streq(s, "forking"))
                        kind = SERVICE_FORKING;
                else if (STR_IN_SET(s, "notify", "notify-reload"))
                        kind = SERVICE_NOTIFY;
                else if (streq(s, "oneshot"))
                        kind = SERVICE_ONESHOT;
                else if (streq(s, "dbus"))
                        kind = SERVICE_DBUS;
                else if (streq(s, "idle")) {
                        transient_warn_ignored("Type=idle");
                        kind = SERVICE_SIMPLE;
                } else
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid Type setting: %s", s);
                if (apply)
                        u->service_kind = kind;
                return 1;
        }
        if (streq(name, "Restart")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                static const struct {
                        const char *name;
                        RestartPolicy policy;
                } table[] = {
                        { "no", RESTART_NO }, { "on-success", RESTART_ON_SUCCESS },
                        { "on-failure", RESTART_ON_FAILURE }, { "on-abnormal", RESTART_ON_ABNORMAL },
                        { "on-watchdog", RESTART_ON_WATCHDOG }, { "on-abort", RESTART_ON_ABORT },
                        { "always", RESTART_ALWAYS },
                };
                for (size_t i = 0; i < ELEMENTSOF(table); i++)
                        if (streq(s, table[i].name)) {
                                if (apply)
                                        u->restart_policy = table[i].policy;
                                return 1;
                        }
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid Restart setting: %s", s);
        }
        if (STR_IN_SET(name, "RemainAfterExit", "GuessMainPID", "RootDirectoryStartOnly")) {
                r = sd_bus_message_read(message, "b", &b);
                if (r < 0)
                        return r;
                if (apply && streq(name, "RemainAfterExit"))
                        u->remain_after_exit = b;
                return 1;
        }
        if (STR_IN_SET(name, "RestartUSec", "TimeoutStartUSec", "TimeoutStopUSec", "TimeoutAbortUSec")) {
                r = sd_bus_message_read(message, "t", &t);
                if (r < 0)
                        return r;
                if (apply) {
                        if (streq(name, "RestartUSec"))
                                u->restart_usec = t;
                        else if (streq(name, "TimeoutStartUSec"))
                                u->timeout_start_usec = t;
                        else if (streq(name, "TimeoutStopUSec"))
                                u->timeout_stop_usec = t;
                }
                return 1;
        }
        if (streq(name, "NotifyAccess")) {
                NotifyAccess a;
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                a = notify_access_from_string(s);
                if (a < 0)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid NotifyAccess setting: %s", s);
                if (apply)
                        u->notify_access = a;
                return 1;
        }
        if (streq(name, "BusName")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!isempty(s) && !service_name_is_valid(s))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid BusName setting: %s", s);
                if (apply && free_and_strdup(&u->bus_name, empty_to_null(s)) < 0)
                        return -ENOMEM;
                return 1;
        }
        if (streq(name, "PIDFile")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!isempty(s) && !path_is_absolute(s))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "PIDFile= path '%s' is not valid", s);
                if (apply && free_and_strdup(&u->pid_file, empty_to_null(s)) < 0)
                        return -ENOMEM;
                return 1;
        }
        /* bus_kill_context_set_transient_property() in the pinned
         * src/core/dbus-kill.c. dbus-broker's transient units send
         * KillMode=process. */
        if (streq(name, "KillMode")) {
                KillMode mode;
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                mode = kill_mode_from_string(s);
                if (mode < 0)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid KillMode setting: %s", s);
                if (apply)
                        u->kill_mode = mode;
                return 1;
        }
        if (STR_IN_SET(name, "SendSIGHUP", "SendSIGKILL")) {
                r = sd_bus_message_read(message, "b", &b);
                if (r < 0)
                        return r;
                if (apply) {
                        if (streq(name, "SendSIGHUP"))
                                u->send_sighup = b;
                        else
                                u->send_sigkill = b;
                }
                return 1;
        }
        if (STR_IN_SET(name, "KillSignal", "RestartKillSignal", "FinalKillSignal")) {
                int32_t signo;
                r = sd_bus_message_read(message, "i", &signo);
                if (r < 0)
                        return r;
                if (!signal_to_string_with_check(signo))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid %s setting: %d", name, signo);
                if (apply) {
                        if (streq(name, "KillSignal"))
                                u->kill_signal = signo;
                        else if (streq(name, "RestartKillSignal"))
                                u->restart_kill_signal = signo;
                        else
                                u->final_kill_signal = signo;
                }
                return 1;
        }
        phase = exec_phase_from_property(name);
        if (phase >= 0 && u->type == UNIT_SERVICE)
                return transient_set_exec(u, name, phase, endswith(name, "Ex"), message, apply, error);
        if (STR_IN_SET(name, "RestartMode", "RestartSteps", "RestartMaxDelayUSec", "RuntimeMaxUSec",
                       "RuntimeRandomizedExtraUSec", "WatchdogUSec", "FileDescriptorStoreMax",
                       "FileDescriptorStorePreserve", "TimeoutStartFailureMode", "TimeoutStopFailureMode",
                       "OOMPolicy", "ExitType", "ReloadSignal", "RestartPreventExitStatus",
                       "RestartForceExitStatus", "SuccessExitStatus", "USBFunctionDescriptors",
                       "USBFunctionStrings", "PermissionsStartOnly", "OpenFile", "ExtraFileDescriptors")) {
                r = sd_bus_message_skip(message, NULL);
                if (r < 0)
                        return r;
                transient_warn_ignored(name);
                return 1;
        }

        /* ExecContext (bus_exec_context_set_transient_property) */
        if (streq(name, "SameProcessGroup")) {
                r = sd_bus_message_read(message, "b", &b);
                if (r < 0)
                        return r;
                if (apply)
                        u->same_pgrp = b;
                return 1;
        }
        if (STR_IN_SET(name, "User", "Group")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!isempty(s) && !valid_user_group_name(s, VALID_USER_ALLOW_NUMERIC|VALID_USER_RELAX))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid %s setting: %s", name, s);
                if (apply) {
                        char **p = streq(name, "User") ? &u->user : &u->group;
                        if (free_and_strdup(p, empty_to_null(s)) < 0)
                                return -ENOMEM;
                }
                return 1;
        }
        if (streq(name, "WorkingDirectory")) {
                bool missing_ok = false;
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!isempty(s)) {
                        if (s[0] == '-') {
                                missing_ok = true;
                                s++;
                        }
                        if (!streq(s, "~") && !path_is_absolute(s))
                                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS,
                                                        "WorkingDirectory= expects an absolute path or '~'");
                }
                if (apply) {
                        if (isempty(s)) {
                                u->working_directory = mfree(u->working_directory);
                                u->working_directory_missing_ok = false;
                        } else {
                                /* bus_set_transient_path(): verbatim, no specifier
                                 * expansion for transient values ("~" is resolved at
                                 * spawn time like in a unit file). */
                                if (free_and_strdup(&u->working_directory, s) < 0)
                                        return -ENOMEM;
                                u->working_directory_missing_ok = missing_ok;
                        }
                }
                return 1;
        }
        if (streq(name, "Environment"))
                return transient_set_environment(u, message, apply, error);
        if (streq(name, "UnsetEnvironment"))
                return transient_set_strv(u, name, &u->unset_environment, message, apply, transient_env_names_valid, error);
        if (streq(name, "PassEnvironment"))
                return transient_set_strv(u, name, &u->pass_environment, message, apply, transient_env_names_valid, error);
        if (streq(name, "EnvironmentFiles")) {
                const char *path;
                int optional;
                bool empty = true;

                r = sd_bus_message_enter_container(message, 'a', "(sb)");
                if (r < 0)
                        return r;
                while ((r = sd_bus_message_read(message, "(sb)", &path, &optional)) > 0) {
                        empty = false;
                        if (!path_is_absolute(path))
                                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Expected absolute environment file path");
                        if (apply && strv_extendf(&u->environment_files, "%s%s", optional ? "-" : "", path) < 0)
                                return -ENOMEM;
                }
                if (r < 0)
                        return r;
                if (empty && apply)
                        u->environment_files = strv_free(u->environment_files);
                return sd_bus_message_exit_container(message);
        }
        if (streq(name, "ExecSearchPath"))
                return transient_set_strv(u, name, &u->exec_search_path, message, apply, NULL, error);
        if (streq(name, "StandardError")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!STR_IN_SET(s, "inherit", "null"))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS,
                                                 "Only StandardError=inherit/null is supported, got: %s", s);
                if (apply) {
                        if (streq(s, "inherit"))
                                u->standard_error = mfree(u->standard_error);
                        else if (free_and_strdup(&u->standard_error, s) < 0)
                                return -ENOMEM;
                }
                return 1;
        }
        if (STR_IN_SET(name, "StandardOutput", "StandardInput")) {
                r = sd_bus_message_read(message, "s", &s);
                if (r < 0)
                        return r;
                if (!STR_IN_SET(s, "inherit", "null", "journal", "journal+console", "kmsg", "tty",
                                "socket", "truncate", "file", "append"))
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid %s setting: %s", name, s);
                if (!STR_IN_SET(s, "inherit", "null"))
                        transient_warn_ignored(name);
                return 1;
        }
        if (STR_IN_SET(name, "StandardInputFileDescriptor", "StandardOutputFileDescriptor",
                       "StandardErrorFileDescriptor")) {
                int32_t fd;
                r = sd_bus_message_read(message, "h", &fd);
                if (r < 0)
                        return r;
                if (fd < 0)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid file descriptor for %s", name);
                if (apply) {
                        /* bus_set_transient_std_fd() in the pinned
                         * src/core/dbus-service.c: keep a CLOEXEC copy >= 3;
                         * unit_spawn() connects it to the child's stdio. */
                        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
                        if (copy < 0)
                                return -errno;
                        int *p = streq(name, "StandardInputFileDescriptor") ? &u->stdin_fd :
                                 streq(name, "StandardOutputFileDescriptor") ? &u->stdout_fd : &u->stderr_fd;
                        safe_close(*p);
                        *p = copy;
                }
                return 1;
        }
        if (STR_IN_SET(name, "UMask", "Nice", "SyslogIdentifier", "TTYPath", "TTYReset", "TTYVHangup",
                       "TTYVTDisallocate", "IgnoreSIGPIPE", "SetLoginEnvironment", "SupplementaryGroups",
                       "RootDirectory", "RootImage", "MountFlags", "PAMName", "SELinuxContext", "AppArmorProfile",
                       "SmackProcessLabel", "NoNewPrivileges", "PrivateTmp", "PrivateDevices", "PrivateNetwork",
                       "PrivateUsers", "ProtectSystem", "ProtectHome", "ProtectKernelTunables", "ProtectKernelModules",
                       "ProtectControlGroups", "ReadWritePaths", "ReadOnlyPaths", "InaccessiblePaths", "BindPaths",
                       "BindReadOnlyPaths", "CapabilityBoundingSet", "AmbientCapabilities", "SystemCallFilter",
                       "RestrictNamespaces", "DevicePolicy", "DeviceAllow", "Delegate", "CPUAccounting",
                       "MemoryAccounting", "TasksAccounting", "IPAccounting", "CPUWeight", "CPUQuota", "MemoryMax",
                       "MemoryHigh", "MemoryLimit", "TasksMax", "LimitNOFILE", "LimitNPROC", "IOSchedulingClass",
                       "IOSchedulingPriority", "CPUSchedulingPolicy", "CPUSchedulingPriority", "KeyringMode",
                       "RuntimeDirectory", "StateDirectory", "CacheDirectory", "LogsDirectory", "ConfigurationDirectory",
                       "RuntimeDirectoryPreserve", "DynamicUser", "RemoveIPC", "MemoryDenyWriteExecute",
                       "LockPersonality", "RestrictRealtime", "RestrictSUIDSGID", "MountAPIVFS", "PrivateIPC",
                       "ProtectHostname", "ProtectClock", "ProtectKernelLogs", "ProtectProc", "ProcSubset",
                       "PrivateMounts", "PrivatePIDs", "RootHash", "RootVerity", "ExtensionImages", "MountImages",
                       "LoadCredential", "SetCredential", "ImportCredential", "NetworkNamespacePath", "IPCNamespacePath",
                       "LogNamespace", "LogFilterPatterns", "LogLevelMax", "LogRateLimitIntervalUSec", "LogRateLimitBurst",
                       "LogExtraFields", "SecureBits", "TimerSlackNSec", "Personality", "CoredumpReceive",
                       "MemoryKSM", "MemoryTHPSwap", "OOMScoreAdjust", "CoredumpFilter", "NUMAPolicy", "NUMAMask",
                       "ExecPaths", "NoExecPaths", "ExecSearchPathEx", "StateDirectoryQuota", "RootEphemeral",
                       "RootImagePolicy", "MountImagePolicy", "ExtensionImagePolicy", "RootHashSignature",
                       "RootImageOptions", "BindLogSockets", "PrivateBPF", "BPFDelegateCommands", "BPFDelegateMaps",
                       "BPFDelegatePrograms", "BPFDelegateAttachments", "RestrictFileSystems", "RestrictNetworkInterfaces",
                       "NFTSet", "DelegateSubgroup", "MemoryZSwapMax", "MemoryZSwapWriteback", "StartupMemoryLow",
                       "StartupMemoryHigh", "StartupMemoryMax", "StartupMemorySwapMax", "StartupMemoryZSwapMax",
                       "DefaultMemoryMin", "DefaultMemoryLow", "DefaultStartupMemoryLow", "MemoryMin", "MemoryLow",
                       "MemorySwapMax", "ManagedOOMSwap", "ManagedOOMMemoryPressure", "ManagedOOMMemoryPressureLimit",
                       "ManagedOOMPreference", "MemoryPressureWatch", "MemoryPressureThresholdUSec", "CPUQuotaPeriodUSec",
                       "AllowedCPUs", "StartupAllowedCPUs", "AllowedMemoryNodes", "StartupAllowedMemoryNodes",
                       "DisableControllers", "DelegateControllers", "IPIngressFilterPath", "IPEgressFilterPath",
                       "SocketBindAllow", "SocketBindDeny", "StartupCPUWeight", "StartupIOWeight", "IOWeight",
                       "IODeviceWeight", "IOReadBandwidthMax", "IOWriteBandwidthMax", "IOReadIOPSMax", "IOWriteIOPSMax",
                       "IODeviceLatencyTargetUSec", "BlockIOWeight", "StartupBlockIOWeight", "BlockIODeviceWeight",
                       "BlockIOReadBandwidth", "BlockIOWriteBandwidth", "TasksMaxScale", "EffectiveCPUs",
                       "EffectiveMemoryNodes", "CPUAffinity", "CPUSchedulingResetOnFork", "LimitCPU", "LimitFSIZE",
                       "LimitDATA", "LimitSTACK", "LimitCORE", "LimitRSS", "LimitAS", "LimitMEMLOCK", "LimitLOCKS",
                       "LimitSIGPENDING", "LimitMSGQUEUE", "LimitNICE", "LimitRTPRIO", "LimitRTTIME")) {
                r = sd_bus_message_skip(message, NULL);
                if (r < 0)
                        return r;
                transient_warn_ignored(name);
                return 1;
        }
        if (STR_IN_SET(name, "Sockets")) {
                _cleanup_strv_free_ char **l = NULL;
                r = sd_bus_message_read_strv(message, &l);
                if (r < 0)
                        return r;
                STRV_FOREACH(n, l)
                        if (!endswith(*n, ".socket"))
                                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid Sockets= unit: %s", *n);
                if (apply) {
                        if (strv_isempty(l)) {
                                u->sockets = strv_free(u->sockets);
                                u->sockets_set = false;
                        } else {
                                STRV_FOREACH(n, l) {
                                        if (strv_extend(&u->sockets, *n) < 0)
                                                return -ENOMEM;
                                }
                                u->sockets_set = true;
                        }
                }
                return 1;
        }
        return 0;
}

static int transient_set_properties(
                Unit *u,
                sd_bus_message *message,
                bool *ret_add_ref,
                sd_bus_error *error) {

        bool for_real = false;
        int r;

        r = sd_bus_message_enter_container(message, 'a', "(sv)");
        if (r < 0)
                return r;
        for (;;) {
                const char *name;

                r = sd_bus_message_enter_container(message, 'r', "sv");
                if (r < 0)
                        return r;
                if (r == 0) {
                        if (for_real)
                                break;
                        r = sd_bus_message_rewind(message, false);
                        if (r < 0)
                                return r;
                        for_real = true;
                        continue;
                }
                r = sd_bus_message_read(message, "s", &name);
                if (r < 0)
                        return r;
                r = sd_bus_message_enter_container(message, 'v', NULL);
                if (r < 0)
                        return r;
                r = transient_set_property(u, name, message, for_real, ret_add_ref, error);
                if (r < 0)
                        return r;
                if (r == 0)
                        return sd_bus_error_setf(error, SD_BUS_ERROR_PROPERTY_READ_ONLY,
                                                 "Cannot set property %s, or unknown property.", name);
                r = sd_bus_message_exit_container(message);
                if (r < 0)
                        return r;
                r = sd_bus_message_exit_container(message);
                if (r < 0)
                        return r;
        }
        return sd_bus_message_exit_container(message);
}

/* unit_is_pristine() in the pinned src/core/unit.c. */
static bool unit_is_pristine(Unit *u) {
        return IN_SET(u->load_state, UNIT_NOT_FOUND, UNIT_LOADED) &&
               !u->fragment_path && !u->job && !u->transient && u->active_state == UNIT_INACTIVE &&
               u->phase == PHASE_IDLE && u->main_pid <= 0 && u->control_pid <= 0 && !u->start_requested;
}

typedef struct PendingTransient {
        Unit *unit;
        Job *job;
        UnitLoadState previous_state;
        bool add_ref, ref_added, was_referenced;
} PendingTransient;

static int transient_unit_from_message(
                Manager *m,
                sd_bus_message *message,
                const char *name,
                PendingTransient *pending,
                sd_bus_error *error) {

        Unit *u;
        int r;

        if (!unit_name_is_valid(name, UNIT_NAME_PLAIN|UNIT_NAME_INSTANCE))
                return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name or type.");
        if (!IN_SET(unit_name_to_type(name), UNIT_SERVICE, UNIT_SOCKET, UNIT_TIMER, UNIT_PATH))
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS,
                                         "Unit type %s does not support transient units.",
                                         unit_type_to_string(unit_name_to_type(name)));
        u = manager_load_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid unit name %s.", name);
        if (u->load_state == UNIT_MASKED)
                return sd_bus_error_setf(error, BUS_ERROR_UNIT_MASKED, "Unit %s is masked.", name);
        if (!unit_is_pristine(u))
                return sd_bus_error_setf(error, BUS_ERROR_UNIT_EXISTS,
                                         "Unit %s was already loaded or has a fragment file.", name);

        pending->unit = u;
        pending->previous_state = u->load_state;
        pending->was_referenced = u->was_referenced;
        r = unit_make_transient(u);
        if (r < 0)
                return r;
        r = transient_set_properties(u, message, &pending->add_ref, error);
        if (r < 0)
                return r;
        r = unit_validate_settings(u);
        if (r < 0)
                return u->load_state == UNIT_BAD_SETTING ? unit_validate_load_state(u, error) : r;
        return 0;
}

static int method_start_transient_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name, *mode;
        _cleanup_free_ PendingTransient *pending = NULL;
        size_t n = 0;
        int r;

        r = sd_bus_message_read(message, "ss", &name, &mode);
        if (r < 0)
                return r;
        if (!STR_IN_SET(mode, "replace", "fail", "replace-irreversibly", "isolate",
                        "ignore-dependencies", "ignore-requirements", "triggering"))
                return sd_bus_error_setf(error, SD_BUS_ERROR_INVALID_ARGS, "Job mode %s is invalid.", mode);

        pending = new0(PendingTransient, 1);
        if (!pending)
                return -ENOMEM;
        n = 1;
        r = transient_unit_from_message(m, message, name, &pending[0], error);
        if (r < 0)
                goto rollback;
        r = sd_bus_message_enter_container(message, 'a', "(sa(sv))");
        if (r < 0)
                goto rollback;
        while ((r = sd_bus_message_enter_container(message, 'r', "sa(sv)")) > 0) {
                const char *aux_name;

                r = sd_bus_message_read(message, "s", &aux_name);
                if (r < 0)
                        goto rollback;
                if (!GREEDY_REALLOC(pending, n + 1)) {
                        r = -ENOMEM;
                        goto rollback;
                }
                pending[n] = (PendingTransient) {};
                r = transient_unit_from_message(m, message, aux_name, &pending[n++], error);
                if (r < 0)
                        goto rollback;
                r = sd_bus_message_exit_container(message);
                if (r < 0)
                        goto rollback;
        }
        if (r < 0)
                goto rollback;
        r = sd_bus_message_exit_container(message);
        if (r < 0)
                goto rollback;

        for (size_t i = 0; i < n; i++) {
                if (pending[i].add_ref) {
                        r = bus_unit_add_ref(pending[i].unit, message);
                        if (r < 0)
                                goto rollback;
                        pending[i].ref_added = true;
                }
        }
        for (size_t i = 0; i < n; i++) {
                pending[i].job = job_new(m, pending[i].unit, JOB_START);
                if (!pending[i].job) {
                        r = -ENOMEM;
                        goto rollback;
                }
        }
        /* Publish only after every unit and job has been prepared. */
        for (size_t i = 0; i < n; i++)
                bus_unit_new(pending[i].unit);
        for (size_t i = 0; i < n; i++)
                job_install(pending[i].job);
        for (size_t i = 1; i < n; i++)
                manager_queue_job(m, pending[i].unit->job);
        manager_queue_job(m, pending[0].unit->job);
        return sd_bus_reply_method_return(message, "o", pending[0].unit->job->path);

rollback:
        for (size_t i = 0; i < n; i++) {
                Unit *u = pending[i].unit;
                if (!u)
                        continue;
                job_free(pending[i].job);
                if (pending[i].ref_added)
                        (void) bus_unit_remove_ref(u, message);
                u->was_referenced = pending[i].was_referenced;
                u->stdin_fd = safe_close(u->stdin_fd);
                u->stdout_fd = safe_close(u->stdout_fd);
                u->stderr_fd = safe_close(u->stderr_fd);
                u->collect_inactive_or_failed = false;
                u->transient = false;
                unit_reset_config(u);
                u->load_state = pending[i].previous_state;
        }
        return r;
}

static int method_enable_unit_files_generic(
                sd_bus_message *message,
                Manager *m,
                bool disable,
                sd_bus_error *error) {

        _cleanup_strv_free_ char **files = NULL;
        UnitFileChange *changes = NULL;
        size_t n_changes = 0;
        bool runtime = false, force = false, install_info = false;
        int r;

        r = sd_bus_query_sender_privilege(message, -1);
        if (r < 0)
                return sd_bus_error_set_errno(error, r);
        if (r == 0)
                return sd_bus_error_set(error, SD_BUS_ERROR_ACCESS_DENIED,
                                        "Access denied to unit file management.");

        r = sd_bus_message_read_strv(message, &files);
        if (r < 0)
                return r;
        if (sd_bus_message_is_method_call(message, NULL, "EnableUnitFilesWithFlags") ||
            sd_bus_message_is_method_call(message, NULL, "DisableUnitFilesWithFlags") ||
            sd_bus_message_is_method_call(message, NULL, "DisableUnitFilesWithFlagsAndInstallInfo")) {
                uint64_t flags;
                r = sd_bus_message_read(message, "t", &flags);
                if (r < 0)
                        return r;
                if ((flags & ~7ULL) != 0 || (flags & 4ULL))
                        return sd_bus_error_set(error, SD_BUS_ERROR_INVALID_ARGS,
                                                "Unsupported unit file flags.");
                runtime = flags & 1ULL;
                force = flags & 2ULL;
        } else {
                int runtime_int, force_int = 0;
                r = disable ? sd_bus_message_read(message, "b", &runtime_int) :
                              sd_bus_message_read(message, "bb", &runtime_int, &force_int);
                if (r < 0)
                        return r;
                runtime = runtime_int;
                force = force_int;
        }

        if (disable)
                r = manager_disable_unit_files(m, files, runtime, &install_info, &changes, &n_changes);
        else
                r = manager_enable_unit_files(m, files, runtime, force, &install_info,
                                              &changes, &n_changes);
        if (r < 0) {
                unit_file_changes_free(changes, n_changes);
                return sd_bus_error_set_errnof(error, r, "Failed to %s unit files: %m",
                                               disable ? "disable" : "enable");
        }

        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                goto fail;
        if (!disable || sd_bus_message_is_method_call(message, NULL,
                                                       "DisableUnitFilesWithFlagsAndInstallInfo")) {
                r = sd_bus_message_append(reply, "b", install_info);
                if (r < 0)
                        goto fail;
        }
        r = sd_bus_message_open_container(reply, 'a', "(sss)");
        if (r < 0)
                goto fail;
        for (size_t i = 0; i < n_changes; i++) {
                r = sd_bus_message_append(reply, "(sss)", changes[i].type,
                                          changes[i].path, streq(changes[i].type, "unlink") ? "" : changes[i].source ?: "");
                if (r < 0)
                        goto fail;
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                goto fail;
        r = sd_bus_send(NULL, reply, NULL);
        if (r < 0)
                goto fail;
        if (n_changes > 0) {
                (void) manager_reload(m);
                bus_emit_all(m, "/org/freedesktop/systemd1",
                             "org.freedesktop.systemd1.Manager", "UnitFilesChanged", "");
        }
        unit_file_changes_free(changes, n_changes);
        return 0;
fail:
        unit_file_changes_free(changes, n_changes);
        return r;
}

static int method_enable_unit_files(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_enable_unit_files_generic(message, userdata, false, error);
}

static int method_disable_unit_files(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        return method_enable_unit_files_generic(message, userdata, true, error);
}

static int method_reset_failed_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_get_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", name);
        return unit_method_reset_failed(message, u, error);
}

/* method_kill_unit() in the pinned src/core/dbus-manager.c: dispatch to the
 * unit's Kill handler without loading the unit (systemctl kill). */
static int method_kill_unit(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        const char *name;
        Unit *u;
        int r;

        r = sd_bus_message_read(message, "s", &name);
        if (r < 0)
                return r;
        u = manager_get_unit(m, name);
        if (!u)
                return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_UNIT, "Unit %s not loaded.", name);
        return unit_method_kill(message, u, error);
}

static int method_reset_failed(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Manager *m = ASSERT_PTR(userdata);

        for (Unit *u = m->units; u; u = u->next)
                unit_reset_failed(u);
        return sd_bus_reply_method_return(message, NULL);
}

static int method_get_job(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        uint32_t id;
        int r;

        r = sd_bus_message_read(message, "u", &id);
        if (r < 0)
                return r;
        for (Job *j = m->jobs; j; j = j->next)
                if (j->id == id && !j->finished)
                        return sd_bus_reply_method_return(message, "o", j->path);
        return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_JOB, "Job %u not found.", id);
}

static int method_list_jobs(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Manager *m = ASSERT_PTR(userdata);
        _cleanup_(sd_bus_message_unrefp) sd_bus_message *reply = NULL;
        int r;

        r = sd_bus_message_new_method_return(message, &reply);
        if (r < 0)
                return r;
        r = sd_bus_message_open_container(reply, 'a', "(usssoo)");
        if (r < 0)
                return r;
        for (Job *j = m->jobs; j; j = j->next) {
                if (j->finished)
                        continue;
                r = sd_bus_message_append(reply, "(usssoo)", j->id, j->unit->name,
                                          job_kind_to_string(j->kind), job_is_waiting(j) ? "waiting" : "running",
                                          j->unit->bus_path, j->path);
                if (r < 0)
                        return r;
        }
        r = sd_bus_message_close_container(reply);
        if (r < 0)
                return r;
        return sd_bus_send(NULL, reply, NULL);
}

static int method_clear_jobs(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Manager *m = ASSERT_PTR(userdata);

        for (Unit *u = m->units; u; u = u->next) {
                Job *j = u->job;
                bool waiting = u->start_requested && u->phase == PHASE_IDLE &&
                               u->main_pid <= 0 && u->control_pid <= 0;
                if (j && j->restart_start)
                        continue;
                if (waiting)
                        u->start_requested = false;
                if (j && (waiting || j->start_after_stop || j->queue_next ||
                          j->queue_prev || m->job_queue == j))
                        manager_finish_job(m, u, "canceled");
        }
        return sd_bus_reply_method_return(message, NULL);
}

static int method_cancel_job(sd_bus_message *message, void *userdata, sd_bus_error *error) {
        Manager *m = ASSERT_PTR(userdata);
        uint32_t id;
        int r;

        r = sd_bus_message_read(message, "u", &id);
        if (r < 0)
                return r;
        for (Job *j = m->jobs; j; j = j->next)
                if (j->id == id && !j->finished) {
                        if (job_is_waiting(j))
                                manager_finish_job(m, j->unit, "canceled");
                        return sd_bus_reply_method_return(message, NULL);
                }
        return sd_bus_error_setf(error, BUS_ERROR_NO_SUCH_JOB, "Job %u not found.", id);
}

/* --- manager properties ------------------------------------------------------- */

static int mgr_prop_s(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        const char *v = "";

        if (streq(property, "Version"))
                v = "257 (systemd-lite)";
        else if (streq(property, "Features"))
                v = "-CGROUP -NAMESPACES";
        else if (streq(property, "Architecture"))
                v = "x86-64";
        else if (streq(property, "SystemState"))
                v = m->shutting_down ? "stopping" : "running";
        else if (streq(property, "ControlGroup"))
                v = "";
        else if (streq(property, "LogLevel"))
                v = "info";
        else if (streq(property, "LogTarget"))
                v = "console";
        else if (streq(property, "DefaultStandardOutput"))
                v = "inherit";
        else if (streq(property, "DefaultStandardError"))
                v = "inherit";
        else if (streq(property, "DefaultMemoryPressureWatch"))
                v = "auto";
        return sd_bus_message_append(reply, "s", v);
}

static int mgr_prop_u(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        uint32_t v = 0;

        if (streq(property, "NNames")) {
                for (Unit *u = m->units; u; u = u->next)
                        v++;
        } else if (streq(property, "NFailedUnits")) {
                for (Unit *u = m->units; u; u = u->next)
                        if (u->active_state == UNIT_FAILED)
                                v++;
        } else if (streq(property, "NJobs"))
                v = m->n_jobs;
        else if (streq(property, "DefaultStartLimitBurst"))
                v = 5;
        return sd_bus_message_append(reply, "u", v);
}

static int mgr_prop_t(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        uint64_t v = 0;

        if (streq(property, "UserspaceTimestamp"))
                v = m->startup_timestamp;
        else if (streq(property, "UserspaceTimestampMonotonic"))
                v = m->startup_monotonic;
        else if (streq(property, "DefaultTimeoutStartUSec") || streq(property, "DefaultTimeoutStopUSec") ||
                 streq(property, "DefaultTimeoutAbortUSec"))
                v = 90 * USEC_PER_SEC;
        else if (streq(property, "DefaultRestartUSec"))
                v = 100 * USEC_PER_MSEC;
        else if (streq(property, "DefaultStartLimitIntervalUSec"))
                v = 10 * USEC_PER_SEC;
        else if (streq(property, "DefaultTimerAccuracyUSec"))
                v = USEC_PER_SEC;
        else if (streq(property, "DefaultTasksMax"))
                v = UINT64_MAX;
        return sd_bus_message_append(reply, "t", v);
}

static int mgr_prop_b(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_append(reply, "b", false);
}

static int mgr_prop_y(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_append(reply, "y", (uint8_t) 0);
}

static int mgr_prop_d(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata _unused_,
                sd_bus_error *error _unused_) {

        return sd_bus_message_append(reply, "d", 0.0);
}

static int mgr_prop_unit_path(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        return append_strv(reply, m->unit_paths);
}

static int mgr_prop_environment(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        return append_strv(reply, m->environment);
}

/* --- job object ---------------------------------------------------------------- */

static int job_find(
                sd_bus *bus _unused_,
                const char *path,
                const char *interface _unused_,
                void *userdata,
                void **found,
                sd_bus_error *error _unused_) {

        Manager *m = ASSERT_PTR(userdata);
        const char *p;
        uint32_t id;

        p = startswith(path, "/org/freedesktop/systemd1/job/");
        if (!p)
                return 0;
        if (safe_atou32(p, &id) < 0)
                return 0;
        for (Job *j = m->jobs; j; j = j->next)
                if (j->id == id) {
                        *found = j;
                        return 1;
                }
        return 0;
}

static int job_prop_id(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Job *j = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "u", j->id);
}

static int job_prop_unit(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Job *j = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "(so)", j->unit->name, j->unit->bus_path);
}

static int job_prop_type(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Job *j = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "s", job_kind_to_string(j->kind));
}

static int job_prop_state(
                sd_bus *bus _unused_,
                const char *path _unused_,
                const char *interface _unused_,
                const char *property _unused_,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error _unused_) {

        Job *j = ASSERT_PTR(userdata);
        return sd_bus_message_append(reply, "s", j->finished ? "done" : job_is_waiting(j) ? "waiting" : "running");
}

static int job_method_cancel(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_) {
        Job *j = ASSERT_PTR(userdata);
        if (!j->finished && job_is_waiting(j))
                manager_finish_job(j->manager, j->unit, "canceled");
        return sd_bus_reply_method_return(message, NULL);
}

/* --- vtables -------------------------------------------------------------------- */

#define UNIT_PROP(name, sig, getter, flags) \
        SD_BUS_PROPERTY(name, sig, getter, 0, flags)

static const sd_bus_vtable bus_unit_vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD_WITH_ARGS("Start", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_start, 0),
        SD_BUS_METHOD_WITH_ARGS("Stop", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_stop, 0),
        SD_BUS_METHOD_WITH_ARGS("Reload", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_reload, 0),
        SD_BUS_METHOD_WITH_ARGS("Restart", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_restart, 0),
        SD_BUS_METHOD_WITH_ARGS("TryRestart", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_try_restart, 0),
        SD_BUS_METHOD_WITH_ARGS("ReloadOrRestart", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_reload_or_restart, 0),
        SD_BUS_METHOD_WITH_ARGS("ReloadOrTryRestart", SD_BUS_ARGS("s", mode), SD_BUS_RESULT("o", job),
                                unit_method_reload_or_try_restart, 0),
        SD_BUS_METHOD_WITH_ARGS("Kill", SD_BUS_ARGS("s", whom, "i", signal), SD_BUS_NO_RESULT,
                                unit_method_kill, 0),
        SD_BUS_METHOD("ResetFailed", NULL, NULL, unit_method_reset_failed, 0),
        SD_BUS_METHOD("Ref", NULL, NULL, unit_method_ref, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Unref", NULL, NULL, unit_method_unref, SD_BUS_VTABLE_UNPRIVILEGED),

        UNIT_PROP("Id", "s", unit_prop_id, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Names", "as", unit_prop_names, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Following", "s", unit_prop_empty_s, 0),
        UNIT_PROP("Requires", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Requisite", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Wants", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("BindsTo", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PartOf", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Upholds", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RequiredBy", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RequisiteOf", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WantedBy", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("BoundBy", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("UpheldBy", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ConsistsOf", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Conflicts", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ConflictedBy", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Before", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("After", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnSuccess", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnSuccessOf", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnFailure", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnFailureOf", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Triggers", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TriggeredBy", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PropagatesReloadTo", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ReloadPropagatedFrom", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PropagatesStopTo", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StopPropagatedFrom", "as", unit_prop_dependencies, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("JoinsNamespaceOf", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SliceOf", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RequiresMountsFor", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WantsMountsFor", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Documentation", "as", unit_prop_documentation, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Description", "s", unit_prop_description, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("AccessSELinuxContext", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("LoadState", "s", unit_prop_load_state, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ActiveState", "s", unit_prop_active_state, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("FreezerState", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("SubState", "s", unit_prop_sub_state, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("FragmentPath", "s", unit_prop_fragment_path, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SourcePath", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DropInPaths", "as", unit_prop_dropins, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("UnitFileState", "s", unit_prop_unit_file_state, 0),
        UNIT_PROP("UnitFilePreset", "s", unit_prop_const_s, 0),
        UNIT_PROP("StateChangeTimestamp", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("StateChangeTimestampMonotonic", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("InactiveExitTimestamp", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("InactiveExitTimestampMonotonic", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ActiveEnterTimestamp", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ActiveEnterTimestampMonotonic", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ActiveExitTimestamp", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ActiveExitTimestampMonotonic", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("InactiveEnterTimestamp", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("InactiveEnterTimestampMonotonic", "t", unit_prop_timestamp, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("CanStart", "b", unit_prop_can, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanStop", "b", unit_prop_can, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanReload", "b", unit_prop_can, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanIsolate", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanClean", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanFreeze", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("CanLiveMount", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Job", "(uo)", unit_prop_job, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("StopWhenUnneeded", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RefuseManualStart", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RefuseManualStop", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("AllowIsolate", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DefaultDependencies", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SurviveFinalKillSignal", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnSuccessJobMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnFailureJobMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("IgnoreOnIsolate", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("NeedDaemonReload", "b", unit_prop_bool, 0),
        UNIT_PROP("Markers", "as", unit_prop_empty_as, 0),
        UNIT_PROP("JobTimeoutUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("JobRunningTimeoutUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("JobTimeoutAction", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("JobTimeoutRebootArgument", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ConditionResult", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("AssertResult", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ConditionTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ConditionTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("AssertTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("AssertTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("Conditions", "a(sbbsi)", unit_prop_empty_conditions, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("Asserts", "a(sbbsi)", unit_prop_empty_conditions, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("LoadError", "(ss)", unit_prop_load_error, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Transient", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Perpetual", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StartLimitIntervalUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StartLimitBurst", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("StartLimitAction", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FailureAction", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FailureActionExitStatus", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SuccessAction", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SuccessActionExitStatus", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RebootArgument", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("InvocationID", "ay", unit_prop_invocation_id, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("CollectMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Refs", "as", unit_prop_refs, 0),
        UNIT_PROP("ActivationDetails", "a(ss)", unit_prop_empty_activation_details, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("DebugInvocation", "b", unit_prop_bool, 0),
        SD_BUS_VTABLE_END
};

static const sd_bus_vtable bus_service_vtable[] = {
        SD_BUS_VTABLE_START(0),
        UNIT_PROP("Type", "s", unit_prop_type, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ExitType", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Restart", "s", unit_prop_restart, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PIDFile", "s", unit_prop_pid_file, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("NotifyAccess", "s", unit_prop_notify_access, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("RestartUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartSteps", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartMaxDelayUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartUSecNext", "t", unit_prop_t, 0),
        UNIT_PROP("TimeoutStartUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TimeoutStopUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TimeoutAbortUSec", "t", unit_prop_t, 0),
        UNIT_PROP("TimeoutStartFailureMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TimeoutStopFailureMode", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RuntimeMaxUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RuntimeRandomizedExtraUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WatchdogUSec", "t", unit_prop_t, 0),
        UNIT_PROP("WatchdogTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("WatchdogTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("RootDirectoryStartOnly", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RemainAfterExit", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("GuessMainPID", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        /* bus_kill_vtable in the pinned src/core/dbus-kill.c */
        UNIT_PROP("KillMode", "s", unit_prop_kill_mode, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("KillSignal", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartKillSignal", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FinalKillSignal", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SendSIGKILL", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SendSIGHUP", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WatchdogSignal", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartPreventExitStatus", "(aiai)", unit_prop_exit_status_set, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RestartForceExitStatus", "(aiai)", unit_prop_exit_status_set, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SuccessExitStatus", "(aiai)", unit_prop_exit_status_set, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MainPID", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ControlPID", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("BusName", "s", unit_prop_bus_name, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FileDescriptorStoreMax", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("NFileDescriptorStore", "u", unit_prop_u, 0),
        UNIT_PROP("FileDescriptorStorePreserve", "s", unit_prop_const_s, 0),
        UNIT_PROP("StatusText", "s", unit_prop_status_text, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("StatusErrno", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("StatusBusError", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("StatusVarlinkError", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("Result", "s", unit_prop_result, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ReloadResult", "s", unit_prop_reload_result, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("CleanResult", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("LiveMountResult", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("USBFunctionDescriptors", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("USBFunctionStrings", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("UID", "u", unit_prop_identity_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("GID", "u", unit_prop_identity_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("NRestarts", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("OOMPolicy", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OpenFile", "a(sst)", unit_prop_empty_triples, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ExtraFileDescriptorNames", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ReloadSignal", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ExecMainStartTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainStartTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainExitTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainExitTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainHandoffTimestamp", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainHandoffTimestampMonotonic", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainPID", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainCode", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecMainStatus", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("ExecCondition", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecConditionEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartPre", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartPreEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStart", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartPost", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartPostEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecReload", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecReloadEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStop", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStopEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStopPost", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStopPostEx", "a(sasasttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        /* ExecContext properties (subset relevant to this manager) */
        UNIT_PROP("Environment", "as", unit_prop_environment, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("EnvironmentFiles", "a(sb)", unit_prop_environment_files, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PassEnvironment", "as", unit_prop_strv, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("UnsetEnvironment", "as", unit_prop_strv, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WorkingDirectory", "s", unit_prop_working_directory, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RootDirectory", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("User", "s", unit_prop_user, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Group", "s", unit_prop_group, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SameProcessGroup", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SupplementaryGroups", "as", unit_prop_empty_as, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Slice", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ControlGroup", "s", unit_prop_control_group, 0),
        UNIT_PROP("ControlGroupId", "t", unit_prop_t, 0),
        UNIT_PROP("MemoryCurrent", "t", unit_prop_t, 0),
        UNIT_PROP("MemoryPeak", "t", unit_prop_t, 0),
        UNIT_PROP("MemorySwapCurrent", "t", unit_prop_t, 0),
        UNIT_PROP("MemorySwapPeak", "t", unit_prop_t, 0),
        UNIT_PROP("MemoryZSwapCurrent", "t", unit_prop_t, 0),
        UNIT_PROP("MemoryAvailable", "t", unit_prop_t, 0),
        UNIT_PROP("EffectiveMemoryMax", "t", unit_prop_t, 0),
        UNIT_PROP("EffectiveMemoryHigh", "t", unit_prop_t, 0),
        UNIT_PROP("CPUUsageNSec", "t", unit_prop_t, 0),
        UNIT_PROP("EffectiveCPUs", "ay", unit_prop_invocation_id, 0),
        UNIT_PROP("EffectiveMemoryNodes", "ay", unit_prop_invocation_id, 0),
        UNIT_PROP("TasksCurrent", "t", unit_prop_t, 0),
        UNIT_PROP("EffectiveTasksMax", "t", unit_prop_t, 0),
        UNIT_PROP("IPIngressBytes", "t", unit_prop_t, 0),
        UNIT_PROP("IPIngressPackets", "t", unit_prop_t, 0),
        UNIT_PROP("IPEgressBytes", "t", unit_prop_t, 0),
        UNIT_PROP("IPEgressPackets", "t", unit_prop_t, 0),
        UNIT_PROP("IOReadBytes", "t", unit_prop_t, 0),
        UNIT_PROP("IOReadOperations", "t", unit_prop_t, 0),
        UNIT_PROP("IOWriteBytes", "t", unit_prop_t, 0),
        UNIT_PROP("IOWriteOperations", "t", unit_prop_t, 0),
        SD_BUS_VTABLE_END
};

static const sd_bus_vtable bus_target_vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_VTABLE_END
};

/* Property names/signatures: man/org.freedesktop.systemd1.xml, Timer/Path. */
static const sd_bus_vtable bus_timer_vtable[] = {
        SD_BUS_VTABLE_START(0),
        UNIT_PROP("Unit", "s", unit_prop_timer_unit, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TimersMonotonic", "a(stt)", unit_prop_timers_monotonic, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("TimersCalendar", "a(sst)", unit_prop_timers_calendar, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("OnClockChange", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("OnTimezoneChange", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("NextElapseUSecRealtime", "t", unit_prop_t, 0),
        UNIT_PROP("NextElapseUSecMonotonic", "t", unit_prop_t, 0),
        UNIT_PROP("LastTriggerUSec", "t", unit_prop_t, 0),
        UNIT_PROP("LastTriggerUSecMonotonic", "t", unit_prop_t, 0),
        UNIT_PROP("Result", "s", unit_prop_result, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("AccuracyUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RandomizedDelayUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FixedRandomDelay", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Persistent", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WakeSystem", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RemainAfterElapse", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DeferReactivation", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_VTABLE_END
};

static const sd_bus_vtable bus_path_vtable[] = {
        SD_BUS_VTABLE_START(0),
        UNIT_PROP("Unit", "s", unit_prop_path_unit, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Paths", "a(ss)", unit_prop_paths, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MakeDirectory", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DirectoryMode", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Result", "s", unit_prop_result, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("TriggerLimitIntervalUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TriggerLimitBurst", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_VTABLE_END
};

static const sd_bus_vtable bus_socket_vtable[] = {
        SD_BUS_VTABLE_START(0),
        UNIT_PROP("BindIPv6Only", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Backlog", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TimeoutUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SocketUser", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SocketGroup", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SocketMode", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DirectoryMode", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Accept", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FlushPending", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Writable", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("KeepAlive", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("KeepAliveTimeUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("KeepAliveIntervalUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("KeepAliveProbes", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DeferAcceptUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("NoDelay", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Priority", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ReceiveBuffer", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SendBuffer", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("IPTOS", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("IPTTL", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("FreeBind", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Transparent", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Broadcast", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PassCredentials", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PassFileDescriptorsToExec", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PassSecurity", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PassPacketInfo", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Timestamping", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("RemoveOnStop", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Listen", "a(ss)", unit_prop_listen, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Mark", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MaxConnections", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MaxConnectionsPerSource", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MessageQueueMaxMessages", "x", unit_prop_x, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("MessageQueueMessageSize", "x", unit_prop_x, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TCPCongestion", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ReusePort", "b", unit_prop_bool, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SmackLabel", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SmackLabelIPIn", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("SmackLabelIPOut", "s", unit_prop_empty_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Result", "s", unit_prop_result, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        UNIT_PROP("NConnections", "u", unit_prop_u, 0),
        UNIT_PROP("NAccepted", "u", unit_prop_u, 0),
        UNIT_PROP("NRefused", "u", unit_prop_u, 0),
        UNIT_PROP("FileDescriptorName", "s", unit_prop_empty_s, 0),
        UNIT_PROP("SocketProtocol", "i", unit_prop_i, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TriggerLimitIntervalUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("TriggerLimitBurst", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PollLimitIntervalUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("PollLimitBurst", "u", unit_prop_u, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("DeferTriggerUSec", "t", unit_prop_t, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ExecStartPre", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStartPost", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStopPre", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("ExecStopPost", "a(sasbttttuii)", unit_prop_exec, SD_BUS_VTABLE_PROPERTY_EMITS_INVALIDATION),
        UNIT_PROP("Environment", "as", unit_prop_environment, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("WorkingDirectory", "s", unit_prop_working_directory, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("Slice", "s", unit_prop_const_s, SD_BUS_VTABLE_PROPERTY_CONST),
        UNIT_PROP("ControlGroup", "s", unit_prop_control_group, 0),
        UNIT_PROP("MemoryCurrent", "t", unit_prop_t, 0),
        UNIT_PROP("CPUUsageNSec", "t", unit_prop_t, 0),
        UNIT_PROP("TasksCurrent", "t", unit_prop_t, 0),
        SD_BUS_VTABLE_END
};

static const sd_bus_vtable bus_manager_vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD_WITH_ARGS("GetUnit", SD_BUS_ARGS("s", name), SD_BUS_RESULT("o", unit),
                                method_get_unit, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("LoadUnit", SD_BUS_ARGS("s", name), SD_BUS_RESULT("o", unit),
                                method_load_unit, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("StartUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_start_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("StopUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_stop_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("RestartUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_restart_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("ReloadUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_reload_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("TryRestartUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_try_restart_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("ReloadOrRestartUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_reload_or_restart_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("ReloadOrTryRestartUnit", SD_BUS_ARGS("s", name, "s", mode), SD_BUS_RESULT("o", job),
                                method_reload_or_try_restart_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("ResetFailedUnit", SD_BUS_ARGS("s", name), SD_BUS_NO_RESULT,
                                method_reset_failed_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("KillUnit", SD_BUS_ARGS("s", name, "s", whom, "i", signal), SD_BUS_NO_RESULT,
                                method_kill_unit, 0),
        SD_BUS_METHOD("ResetFailed", NULL, NULL, method_reset_failed, 0),
        SD_BUS_METHOD_WITH_ARGS("GetJob", SD_BUS_ARGS("u", id), SD_BUS_RESULT("o", job),
                                method_get_job, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("CancelJob", SD_BUS_ARGS("u", id), SD_BUS_NO_RESULT,
                                method_cancel_job, 0),
        SD_BUS_METHOD("ClearJobs", NULL, NULL, method_clear_jobs, 0),
        SD_BUS_METHOD("ListUnits", NULL, "a(ssssssouso)", method_list_units, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("ListUnitsFiltered", SD_BUS_ARGS("as", states),
                                SD_BUS_RESULT("a(ssssssouso)", units),
                                method_list_units_filtered, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("ListUnitsByPatterns", SD_BUS_ARGS("as", states, "as", patterns),
                                SD_BUS_RESULT("a(ssssssouso)", units),
                                method_list_units_by_patterns, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("ListUnitsByNames", SD_BUS_ARGS("as", names),
                                SD_BUS_RESULT("a(ssssssouso)", units),
                                method_list_units_by_names, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("ListJobs", NULL, "a(usssoo)", method_list_jobs, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Subscribe", NULL, NULL, method_subscribe, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Unsubscribe", NULL, NULL, method_unsubscribe, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("Reload", NULL, NULL, method_reload, 0),
        SD_BUS_METHOD("ListUnitFiles", NULL, "a(ss)", method_list_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("ListUnitFilesByPatterns", SD_BUS_ARGS("as", states, "as", patterns),
                                SD_BUS_RESULT("a(ss)", unit_files),
                                method_list_unit_files_by_patterns, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("GetUnitFileState", SD_BUS_ARGS("s", file), SD_BUS_RESULT("s", state),
                                method_get_unit_file_state, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("GetUnitProcesses", SD_BUS_ARGS("s", name), SD_BUS_RESULT("a(sus)", processes),
                                method_get_unit_processes, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("StartTransientUnit",
                                SD_BUS_ARGS("s", name, "s", mode, "a(sv)", properties, "a(sa(sv))", aux),
                                SD_BUS_RESULT("o", job),
                                method_start_transient_unit, 0),
        SD_BUS_METHOD_WITH_ARGS("SetEnvironment", SD_BUS_ARGS("as", assignments), SD_BUS_NO_RESULT,
                                method_set_environment, 0),
        SD_BUS_METHOD_WITH_ARGS("UnsetEnvironment", SD_BUS_ARGS("as", names), SD_BUS_NO_RESULT,
                                method_unset_environment, 0),
        SD_BUS_METHOD_WITH_ARGS("UnsetAndSetEnvironment",
                                SD_BUS_ARGS("as", names, "as", assignments), SD_BUS_NO_RESULT,
                                method_unset_and_set_environment, 0),
        /* dbus-broker forwards org.freedesktop.DBus.UpdateActivationEnvironment
         * here as SetActivationEnvironment(a{ss}) (launch/launcher.c);
         * upstream systemd does not export it, accepting it is a no-op. */
        SD_BUS_METHOD("SetActivationEnvironment", "a{ss}", NULL,
                      method_set_activation_environment, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD("GetDefaultTarget", NULL, "s", method_get_default_target, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("EnableUnitFiles",
                                SD_BUS_ARGS("as", files, "b", runtime, "b", force),
                                SD_BUS_RESULT("b", carries_install_info, "a(sss)", changes),
                                method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("DisableUnitFiles",
                                SD_BUS_ARGS("as", files, "b", runtime),
                                SD_BUS_RESULT("a(sss)", changes),
                                method_disable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("EnableUnitFilesWithFlags",
                                SD_BUS_ARGS("as", files, "t", flags),
                                SD_BUS_RESULT("b", carries_install_info, "a(sss)", changes),
                                method_enable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("DisableUnitFilesWithFlags",
                                SD_BUS_ARGS("as", files, "t", flags),
                                SD_BUS_RESULT("a(sss)", changes),
                                method_disable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),
        SD_BUS_METHOD_WITH_ARGS("DisableUnitFilesWithFlagsAndInstallInfo",
                                SD_BUS_ARGS("as", files, "t", flags),
                                SD_BUS_RESULT("b", carries_install_info, "a(sss)", changes),
                                method_disable_unit_files, SD_BUS_VTABLE_UNPRIVILEGED),

        SD_BUS_SIGNAL_WITH_ARGS("UnitNew", SD_BUS_ARGS("s", id, "o", unit), 0),
        SD_BUS_SIGNAL_WITH_ARGS("UnitRemoved", SD_BUS_ARGS("s", id, "o", unit), 0),
        SD_BUS_SIGNAL_WITH_ARGS("JobNew", SD_BUS_ARGS("u", id, "o", job, "s", unit), 0),
        SD_BUS_SIGNAL_WITH_ARGS("JobRemoved", SD_BUS_ARGS("u", id, "o", job, "s", unit, "s", result), 0),
        SD_BUS_SIGNAL_WITH_ARGS("StartupFinished",
                                SD_BUS_ARGS("t", firmware, "t", loader, "t", kernel, "t", initrd,
                                            "t", userspace, "t", total), 0),
        SD_BUS_SIGNAL("UnitFilesChanged", NULL, 0),
        SD_BUS_SIGNAL_WITH_ARGS("Reloading", SD_BUS_ARGS("b", active), 0),

        SD_BUS_PROPERTY("Version", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("Features", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("Virtualization", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("ConfidentialVirtualization", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("Architecture", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("Tainted", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("UserspaceTimestamp", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("UserspaceTimestampMonotonic", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("NNames", "u", mgr_prop_u, 0, 0),
        SD_BUS_PROPERTY("NFailedUnits", "u", mgr_prop_u, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_PROPERTY("NJobs", "u", mgr_prop_u, 0, 0),
        SD_BUS_PROPERTY("NInstalledJobs", "u", mgr_prop_u, 0, 0),
        SD_BUS_PROPERTY("NFailedJobs", "u", mgr_prop_u, 0, 0),
        SD_BUS_PROPERTY("Progress", "d", mgr_prop_d, 0, 0),
        SD_BUS_PROPERTY("Environment", "as", mgr_prop_environment, 0, 0),
        SD_BUS_PROPERTY("ConfirmSpawn", "b", mgr_prop_b, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("ShowStatus", "b", mgr_prop_b, 0, 0),
        SD_BUS_PROPERTY("UnitPath", "as", mgr_prop_unit_path, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultStandardOutput", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultStandardError", "s", mgr_prop_s, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("ControlGroup", "s", mgr_prop_s, 0, 0),
        SD_BUS_PROPERTY("SystemState", "s", mgr_prop_s, 0, 0),
        SD_BUS_PROPERTY("ExitCode", "y", mgr_prop_y, 0, 0),
        SD_BUS_PROPERTY("DefaultTimerAccuracyUSec", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultTimeoutStartUSec", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultTimeoutStopUSec", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultTimeoutAbortUSec", "t", mgr_prop_t, 0, 0),
        SD_BUS_PROPERTY("DefaultRestartUSec", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultStartLimitIntervalUSec", "t", mgr_prop_t, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultStartLimitBurst", "u", mgr_prop_u, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("DefaultTasksMax", "t", mgr_prop_t, 0, 0),
        SD_BUS_PROPERTY("DefaultMemoryPressureWatch", "s", mgr_prop_s, 0, 0),
        SD_BUS_PROPERTY("LogLevel", "s", mgr_prop_s, 0, 0),
        SD_BUS_PROPERTY("LogTarget", "s", mgr_prop_s, 0, 0),
        SD_BUS_VTABLE_END
};

static const sd_bus_vtable bus_job_vtable[] = {
        SD_BUS_VTABLE_START(0),
        SD_BUS_METHOD("Cancel", NULL, NULL, job_method_cancel, 0),
        SD_BUS_PROPERTY("Id", "u", job_prop_id, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("Unit", "(so)", job_prop_unit, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("JobType", "s", job_prop_type, 0, SD_BUS_VTABLE_PROPERTY_CONST),
        SD_BUS_PROPERTY("State", "s", job_prop_state, 0, SD_BUS_VTABLE_PROPERTY_EMITS_CHANGE),
        SD_BUS_VTABLE_END
};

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
        char *name;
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
        free(r->name);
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

static int bus_unit_add_ref(Unit *u, sd_bus_message *message) {
        sd_bus *bus = bus_context_sender_bus(u->manager, message);
        const char *sender = sd_bus_message_get_sender(message);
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
        if (!sender)
                return -EINVAL;
        for (UnitRef *q = u->manager->bus ? u->manager->bus->unit_refs : NULL; q; q = q->next)
                if (q->unit == u && q->bus == bus) {
                        q->n++;
                        return 0;
                }
        UnitRef *r2 = new0(UnitRef, 1);
        if (!r2)
                return -ENOMEM;
        *r2 = (UnitRef) { .unit = u, .bus = bus, .name = strdup(sender), .n = 1 };
        if (!r2->name) {
                free(r2);
                return -ENOMEM;
        }
        r = bus_context_watch_peer(u->manager, bus, unit_ref_peer_gone, r2);
        if (r < 0) {
                free(r2->name);
                free(r2);
                return r;
        }
        r2->next = u->manager->bus->unit_refs;
        u->manager->bus->unit_refs = r2;
        return 0;
}

static int bus_unit_remove_ref(Unit *u, sd_bus_message *message) {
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

static int bus_setup_vtables(BusContext *c, sd_bus *bus) {
        Manager *m = c->manager;
        int r;

        r = sd_bus_add_object_vtable(bus, NULL, "/org/freedesktop/systemd1",
                                     "org.freedesktop.systemd1.Manager", bus_manager_vtable, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Unit", bus_unit_vtable, unit_find, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Service", bus_service_vtable, unit_find_service, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Target", bus_target_vtable, unit_find_target, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Socket", bus_socket_vtable, unit_find_socket, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Timer", bus_timer_vtable, unit_find_timer, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/unit",
                                       "org.freedesktop.systemd1.Path", bus_path_vtable, unit_find_path, m);
        if (r < 0)
                return r;
        r = sd_bus_add_fallback_vtable(bus, NULL, "/org/freedesktop/systemd1/job",
                                       "org.freedesktop.systemd1.Job", bus_job_vtable, job_find, m);
        if (r < 0)
                return r;
        r = sd_bus_add_object_manager(bus, NULL, "/org/freedesktop/systemd1");
        if (r < 0)
                return r;
        return 0;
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
        for (Unit *u = c->manager->units; u; u = u->next)
                bus_unit_unwatch_name(u);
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

static void bus_emit_all(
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
        if (c->api_bus) {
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
        bool api = c->api_bus &&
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

static void bus_unit_new(Unit *u) {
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
                if (c->api_bus)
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
