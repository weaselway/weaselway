/* See bus-watch.h. */

#include "bus-watch.h"

#include <stdbool.h>

/* How long to wait before connecting again. */
#define RECONNECT_SECONDS 3

struct bus_watch {
    GBusType bus;
    const char *what;
    const struct bus_watch_handler *handler;
    void *data;

    /* Cancelled when the watch is freed. */
    GCancellable *cancellable;
    GDBusConnection *connection;
    guint reconnect_id;
    /* Said once that there is no bus. */
    bool complained;
};

static void connect_bus(struct bus_watch *watch);

static gboolean
on_reconnect(gpointer data)
{
    struct bus_watch *watch = data;

    watch->reconnect_id = 0;
    connect_bus(watch);
    return G_SOURCE_REMOVE;
}

static void
no_bus(struct bus_watch *watch, const GError *error)
{
    if (!watch->complained)
        g_warning("%s: no bus: %s; trying again every %d s", watch->what, error->message,
                  RECONNECT_SECONDS);
    watch->complained = true;
    watch->reconnect_id = g_timeout_add_seconds(RECONNECT_SECONDS, on_reconnect, watch);
}

static void
on_closed(GDBusConnection *connection, gboolean remote_peer_vanished, GError *error, gpointer data)
{
    struct bus_watch *watch = data;

    g_message("%s: the bus went away; connecting again in %d s", watch->what, RECONNECT_SECONDS);
    g_signal_handlers_disconnect_by_data(connection, watch);
    watch->handler->lost(watch->data);
    g_clear_object(&watch->connection);
    watch->reconnect_id = g_timeout_add_seconds(RECONNECT_SECONDS, on_reconnect, watch);
}

static void
on_connection(GObject *object, GAsyncResult *result, gpointer data)
{
    g_autoptr(GError) error = NULL;
    GDBusConnection *connection = g_dbus_connection_new_for_address_finish(result, &error);
    struct bus_watch *watch = data;

    if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED))
        return;
    if (!connection) {
        no_bus(watch, error);
        return;
    }

    watch->complained = false;
    /* weaselwayd is not to exit because a bus went. */
    g_dbus_connection_set_exit_on_close(connection, FALSE);
    watch->connection = connection;
    g_signal_connect(connection, "closed", G_CALLBACK(on_closed), watch);
    watch->handler->connected(watch->data, connection);
}

static void
connect_bus(struct bus_watch *watch)
{
    g_autoptr(GError) error = NULL;
    g_autofree char *address = g_dbus_address_get_for_bus_sync(watch->bus, watch->cancellable, &error);

    if (!address) {
        no_bus(watch, error);
        return;
    }
    g_dbus_connection_new_for_address(address,
                                      G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
                                          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION,
                                      NULL, watch->cancellable, on_connection, watch);
}

struct bus_watch *
bus_watch_new(GBusType bus, const char *what, const struct bus_watch_handler *handler, void *data)
{
    struct bus_watch *watch = g_new0(struct bus_watch, 1);

    *watch = (struct bus_watch){ .bus = bus, .what = what, .handler = handler, .data = data };
    watch->cancellable = g_cancellable_new();
    connect_bus(watch);
    return watch;
}

void
bus_watch_free(struct bus_watch *watch)
{
    if (!watch)
        return;

    g_cancellable_cancel(watch->cancellable);
    g_clear_handle_id(&watch->reconnect_id, g_source_remove);
    if (watch->connection) {
        g_signal_handlers_disconnect_by_data(watch->connection, watch);
        /* A private connection stays open while anything holds it. */
        g_dbus_connection_close(watch->connection, NULL, NULL, NULL);
        g_clear_object(&watch->connection);
    }
    g_clear_object(&watch->cancellable);
    g_free(watch);
}
