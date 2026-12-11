/*
 * A D-Bus connection that is made again when its bus goes, for a part of
 * weaselwayd that talks to a session or system service.
 *
 * Logging out of GNOME stops the user's session bus while weaselwayd keeps
 * running, and the next login starts a new one. GLib's shared connection stays
 * closed then, so this is a private one: when it closes, the user is told to
 * drop everything made on it, and a new connection follows a few seconds later.
 */

#ifndef WEASELWAY_BUS_WATCH_H
#define WEASELWAY_BUS_WATCH_H

#include <gio/gio.h>

struct bus_watch;

struct bus_watch_handler {
    /* A new connection; the watch owns it. */
    void (*connected)(void *data, GDBusConnection *connection);
    /* The connection closed: drop every proxy and watch made on it. */
    void (*lost)(void *data);
};

/* @what names the user in the log. */
struct bus_watch *bus_watch_new(GBusType bus, const char *what, const struct bus_watch_handler *handler,
                                void *data);
void bus_watch_free(struct bus_watch *watch);

#endif
