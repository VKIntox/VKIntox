// Regression test for the layer's symbol-scope hygiene.
//
// libvkintox.so must not pull GLib/GIO into the process's global symbol scope
// when the Vulkan loader loads it. Rosemary's libwebkitgtk depends on a shim,
// librosemary-webkit.so, that interposes g_spawn_sync() to redirect WebKit's
// helper processes into the runner's bundled libexec directory. If system GLib
// is loaded first, the shim loses that lookup and WebKit tries a build-time Nix
// store path, aborting the game when a private-server web view opens.
//
// The portal file dialog used to link GIO into the layer directly. It now lives
// in libvkintox_portal.so, loaded lazily with RTLD_LOCAL.

#include <dlfcn.h>
#include <cstdio>

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        std::fprintf(stderr, "usage: %s <libvkintox.so>\n", argv[0]);
        return 77;
    }

    // Match the Vulkan loader: layers are opened into the global scope.
    void* layer = dlopen(argv[1], RTLD_NOW | RTLD_GLOBAL);
    if (!layer)
    {
        std::fprintf(stderr, "dlopen(%s): %s\n", argv[1], dlerror());
        return 1;
    }

    if (dlsym(RTLD_DEFAULT, "g_spawn_sync") != nullptr)
    {
        std::fprintf(stderr, "g_spawn_sync resolved globally after loading the layer; "
                             "GLib leaked into the process scope and will break Rosemary's WebKit shim\n");
        return 1;
    }
    if (dlsym(RTLD_DEFAULT, "g_subprocess_launcher_spawnv") != nullptr)
    {
        std::fprintf(stderr, "g_subprocess_launcher_spawnv resolved globally after loading the layer\n");
        return 1;
    }

    return 0;
}
