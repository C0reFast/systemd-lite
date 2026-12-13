/* SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once

#include "manager.h"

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

int service_prop_execution(
                sd_bus *bus,
                const char *path,
                const char *interface,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error);
int unit_prop_exit_status_set(
                sd_bus *bus,
                const char *path,
                const char *interface,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error);
int unit_prop_environment(
                sd_bus *bus,
                const char *path,
                const char *interface,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error);
int unit_prop_environment_files(
                sd_bus *bus,
                const char *path,
                const char *interface,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error);
int unit_prop_exec(
                sd_bus *bus,
                const char *path,
                const char *interface,
                const char *property,
                sd_bus_message *reply,
                void *userdata,
                sd_bus_error *error);
int append_strv(sd_bus_message *m, char *const *l);
int unit_validate_load_state(Unit *u, sd_bus_error *error);
CommandPhase exec_phase_from_property(const char *property);
int unit_method_start_generic(
                sd_bus_message *message,
                Unit *u,
                JobKind kind,
                sd_bus_error *error);
void unit_reset_failed(Unit *u);
int unit_method_reset_failed(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_);
int unit_method_kill(sd_bus_message *message, void *userdata, sd_bus_error *error);
int unit_method_get_processes(sd_bus_message *message, void *userdata, sd_bus_error *error _unused_);
int bus_setup_vtables(BusContext *c, sd_bus *bus);
int job_find(
                sd_bus *bus _unused_,
                const char *path,
                const char *interface _unused_,
                void *userdata,
                void **found,
                sd_bus_error *error _unused_);
extern const sd_bus_vtable bus_manager_vtable[];
extern const sd_bus_vtable bus_job_vtable[];
int method_start_transient_unit(sd_bus_message *message, void *userdata, sd_bus_error *error);
int bus_unit_add_ref(Unit *u, sd_bus_message *message);
int bus_unit_remove_ref(Unit *u, sd_bus_message *message);
void bus_emit_all(
                Manager *m,
                const char *path,
                const char *interface,
                const char *member,
                const char *types,
                ...);
void bus_unit_new(Unit *u);
