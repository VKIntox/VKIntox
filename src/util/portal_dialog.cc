// XDG desktop portal file chooser, isolated in its own shared object.
//
// This lives outside libvkintox.so on purpose. Linking GIO/GLib into the
// layer makes the system GLib visible in the global symbol scope before the
// game loads its own libraries, which preempts Rosemary's
// librosemary-webkit.so shim over g_spawn_sync(). WebKit then tries to exec
// its helpers from the build-time Nix store instead of the runner's bundled
// libexec directory and the game aborts. The layer loads this module lazily
// with RTLD_LOCAL, so its GLib stays out of that scope.

#include "util/util.hh"

#include <gio/gio.h>
#include <glib.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    enum class PortalResult { None, Success, Cancelled, Unavailable };
    enum class Kind { OpenFile = 0, OpenDirectory = 1, SaveFile = 2 };

    struct PortalRequest
    {
        bool pending = false;
        bool done = false;
        Kind kind = Kind::OpenFile;
        PortalResult result = PortalResult::None;
        std::string path;
        GDBusConnection* bus = nullptr;
        guint subscription = 0;
        std::chrono::steady_clock::time_point deadline;
    };

    PortalRequest g_portal;

    void onPortalResponse(GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*,
                          GVariant* parameters, gpointer)
    {
        guint response = 2;   // 0 = success, 1 = cancelled, 2 = other
        GVariant* results = nullptr;
        g_variant_get(parameters, "(u@a{sv})", &response, &results);
        if (response == 0 && results)
        {
            GVariant* uris = g_variant_lookup_value(results, "uris", G_VARIANT_TYPE_STRING_ARRAY);
            if (uris)
            {
                gsize n = 0;
                const gchar** items = g_variant_get_strv(uris, &n);
                if (n > 0 && items[0])
                {
                    gchar* path = g_filename_from_uri(items[0], nullptr, nullptr);
                    if (path)
                    {
                        g_portal.path = path;
                        g_free(path);
                    }
                }
                g_free((gpointer)items);
                g_variant_unref(uris);
            }
        }
        if (results)
            g_variant_unref(results);
        g_portal.result = (!g_portal.path.empty()) ? PortalResult::Success : PortalResult::Cancelled;
        g_portal.done = true;
    }

    void onPortalCallDone(GObject* source, GAsyncResult* res, gpointer)
    {
        GError* error = nullptr;
        GVariant* reply = g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), res, &error);
        if (!reply)
        {
            if (error)
                g_error_free(error);
            g_portal.result = PortalResult::Unavailable;
            g_portal.done = true;
        }
        else
        {
            g_variant_unref(reply);
        }
    }

    bool startPortalRequest(const std::string& title, Kind kind,
                            const std::vector<std::string>& globFilters,
                            const std::string& suggestedName)
    {
        if (g_portal.pending)
            return true;

        g_portal = PortalRequest{};
        g_portal.pending = true;
        g_portal.kind = kind;
        g_portal.deadline = std::chrono::steady_clock::now() + std::chrono::minutes(5);

        GError* error = nullptr;
        GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
        if (!bus)
        {
            if (error)
                g_error_free(error);
            g_portal = PortalRequest{};
            return false;
        }
        g_portal.bus = bus;

        // Request path is /org/freedesktop/portal/desktop/request/<sender>/<token>
        // where <sender> is our unique name without ':' and with '.' -> '_'.
        const gchar* sender = g_dbus_connection_get_unique_name(bus);
        std::string sender_token = sender ? (sender + 1) : "0";
        std::replace(sender_token.begin(), sender_token.end(), '.', '_');
        const std::string token = "vkintox" + std::to_string(g_random_int());
        const std::string request_path =
            "/org/freedesktop/portal/desktop/request/" + sender_token + "/" + token;

        // Subscribe before calling, or a fast response can be missed.
        g_portal.subscription = g_dbus_connection_signal_subscribe(
            bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response",
            request_path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE, onPortalResponse, nullptr, nullptr);

        GVariantBuilder options;
        g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&options, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
        g_variant_builder_add(&options, "{sv}", "modal", g_variant_new_boolean(TRUE));
        if (kind != Kind::SaveFile)
        {
            g_variant_builder_add(&options, "{sv}", "directory", g_variant_new_boolean(kind == Kind::OpenDirectory));
            g_variant_builder_add(&options, "{sv}", "multiple", g_variant_new_boolean(FALSE));
        }
        else if (!suggestedName.empty())
        {
            g_variant_builder_add(&options, "{sv}", "current_name", g_variant_new_string(suggestedName.c_str()));
        }
        if ((kind == Kind::OpenFile || kind == Kind::SaveFile) && !globFilters.empty())
        {
            // filters is a(sa(us)): (name, [(0 = glob, pattern)]). all the
            // patterns share one user-visible filter.
            GVariantBuilder patterns;
            g_variant_builder_init(&patterns, G_VARIANT_TYPE("a(us)"));
            for (const auto& glob : globFilters)
                g_variant_builder_add(&patterns, "(us)", static_cast<guint32>(0), glob.c_str());
            GVariantBuilder filters;
            g_variant_builder_init(&filters, G_VARIANT_TYPE("a(sa(us))"));
            g_variant_builder_add(&filters, "{sv}", "Matching files", &patterns);
            g_variant_builder_add(&options, "{sv}", "filters", g_variant_builder_end(&filters));
        }

        // Empty parent_window is valid and required under Flatpak; an X11/Wayland
        // handle from inside the sandbox would be rejected. Async so we return now.
        g_dbus_connection_call(
            bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
            "org.freedesktop.portal.FileChooser",
            kind == Kind::SaveFile ? "SaveFile" : "OpenFile",
            g_variant_new("(ssa{sv})", "", title.c_str(), &options),
            G_VARIANT_TYPE("(o)"), G_DBUS_CALL_FLAGS_NONE, -1, nullptr, onPortalCallDone, nullptr);
        return true;
    }
} // namespace

extern "C"
{
    bool vkintox_portal_start(const char* title, int kind,
                              const char* const* filters, int filterCount,
                              const char* suggestedName)
    {
        if (kind < 0 || kind > 2)
            return false;

        std::vector<std::string> globFilters;
        globFilters.reserve(filterCount > 0 ? static_cast<size_t>(filterCount) : 0);
        for (int i = 0; i < filterCount; ++i)
            if (filters && filters[i])
                globFilters.emplace_back(filters[i]);

        return startPortalRequest(title ? title : "",
                                  static_cast<Kind>(kind),
                                  globFilters,
                                  suggestedName ? suggestedName : "");
    }

    // True when a result is ready. kind must match the request that is pending.
    bool vkintox_portal_poll(int kind, int* result, char** outPath)
    {
        if (result)
            *result = 0;
        if (outPath)
            *outPath = nullptr;
        if (!g_portal.pending || static_cast<int>(g_portal.kind) != kind)
            return false;

        while (g_main_context_iteration(nullptr, FALSE))
        {
        }

        if (!g_portal.done && std::chrono::steady_clock::now() > g_portal.deadline)
        {
            g_portal.result = PortalResult::Unavailable;
            g_portal.done = true;
        }
        if (!g_portal.done)
            return false;

        if (result)
            *result = static_cast<int>(g_portal.result);
        if (outPath && !g_portal.path.empty())
            *outPath = ::strdup(g_portal.path.c_str());

        if (g_portal.bus && g_portal.subscription)
            g_dbus_connection_signal_unsubscribe(g_portal.bus, g_portal.subscription);
        if (g_portal.bus)
            g_object_unref(g_portal.bus);
        g_portal = PortalRequest{};
        return true;
    }

    bool vkintox_portal_pending()
    {
        return g_portal.pending;
    }

    void vkintox_portal_free(char* path)
    {
        std::free(path);
    }
}
