#include "util/util.hh"

#include "util/c_resource.hh"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <dlfcn.h>
#include <filesystem>
#include <fcntl.h>
#include <iostream>
#include <sys/wait.h>
#include <unistd.h>


namespace VKIntox
{
    void addUniqueCString(std::vector<const char*>& stringVector, const char* addString)
    {
        for (const char* other : stringVector)
        {
            if (other == std::string(addString))
            {
                return;
            }
        }
        stringVector.push_back(addString);
    }

    void outputInColor(std::string output, Color foreground, Color background)
    {
        std::vector<std::string> magicNumbers;
        switch (foreground)
        {
            case Color::black: magicNumbers.push_back("30"); break;
            case Color::red: magicNumbers.push_back("31"); break;
            case Color::green: magicNumbers.push_back("32"); break;
            case Color::yellow: magicNumbers.push_back("33"); break;
            case Color::blue: magicNumbers.push_back("34"); break;
            case Color::magenta: magicNumbers.push_back("35"); break;
            case Color::cyan: magicNumbers.push_back("36"); break;
            case Color::white: magicNumbers.push_back("37"); break;
            default: break;
        }
        switch (background)
        {
            case Color::black: magicNumbers.push_back("40"); break;
            case Color::red: magicNumbers.push_back("41"); break;
            case Color::green: magicNumbers.push_back("42"); break;
            case Color::yellow: magicNumbers.push_back("43"); break;
            case Color::blue: magicNumbers.push_back("44"); break;
            case Color::magenta: magicNumbers.push_back("45"); break;
            case Color::cyan: magicNumbers.push_back("46"); break;
            case Color::white: magicNumbers.push_back("47"); break;
            default: break;
        }
        std::string magicString = "";
        for (bool first = true; auto& magicNumber : magicNumbers)
        {
            if (!first)
            {
                magicString += ";";
            }
            magicString += magicNumber;
            first = false;
        }
        if (magicString.size() == 0 || !isatty(fileno(stdout)))
        {
            std::cout << output << std::endl;
        }
        else
        {
            std::cout << "\033[" << magicString << "m" << output << "\033[0m" << std::endl;
        }
    }
    bool openInShell(const char* url)
    {
        if (url == nullptr || *url == '\0')
            return false;

        // a flatpak sandbox cannot reach the host's openers directly, so hand the
        // url to the host. everywhere else xdg-open is the standard opener.
        const bool flatpak = access("/.flatpak-info", F_OK) == 0;
        const char* args[5] = {};
        int arg = 0;
        if (flatpak)
        {
            args[arg++] = "flatpak-spawn";
            args[arg++] = "--host";
        }
        args[arg++] = "xdg-open";
        args[arg++] = url;

        // double-fork so the opener is detached from the game and cannot linger
        // as a zombie. only async-signal-safe calls run between fork and exec.
        const pid_t pid = fork();
        if (pid < 0)
            return false;
        if (pid == 0)
        {
            setsid();
            const pid_t grandchild = fork();
            if (grandchild == 0)
            {
                execvp(args[0], const_cast<char* const*>(args));
                _exit(127);
            }
            _exit(grandchild < 0 ? 127 : 0);
        }

        int status = 0;
        waitpid(pid, &status, 0);
        return true;
    }

    bool writeAtomically(const std::string& path, const std::string& contents)
    {
        std::string temporary = path + ".tmp-XXXXXX";
        std::vector<char> name(temporary.begin(), temporary.end());
        name.push_back('\0');
        // mkstemp rewrites name in place, so the real path only exists after
        // the call, which is what makes unlink-on-failure target the right file
        UniqueFd fd(mkstemp(name.data()));
        if (!fd)
            return false;

        size_t offset = 0;
        bool success = true;
        while (offset < contents.size())
        {
            const ssize_t count = write(fd.get(), contents.data() + offset, contents.size() - offset);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0)
            {
                success = false;
                break;
            }
            offset += static_cast<size_t>(count);
        }
        if (success && fsync(fd.get()) != 0)
            success = false;

        // the close result is part of the answer, not cleanup noise: with
        // deferred writeback a full or failed disk only reports itself here
        if (!fd.close())
            success = false;

        if (success && std::rename(name.data(), path.c_str()) == 0)
            return true;
        unlink(name.data());
        return false;
    }

#ifdef VKINTOX_HAVE_GIO
    namespace
    {
        using PortalStartFn = bool (*)(const char*, int, const char* const*, int, const char*);
        using PortalPollFn = bool (*)(int, int*, char**);
        using PortalPendingFn = bool (*)();
        using PortalFreeFn = void (*)(char*);

        struct PortalApi
        {
            PortalStartFn start = nullptr;
            PortalPollFn poll = nullptr;
            PortalPendingFn pending = nullptr;
            PortalFreeFn freePath = nullptr;
        };

        // The portal implementation is a separate shared object because its
        // GIO/GLib must never enter the process's global symbol scope before the
        // game loads its own libraries; Rosemary's WebKit shim over g_spawn_sync
        // depends on winning that order. RTLD_LOCAL keeps it isolated.
        PortalApi loadPortalApi()
        {
            PortalApi api;
            std::string module = "libvkintox_portal.so";

            Dl_info info{};
            if (dladdr(reinterpret_cast<void*>(&loadPortalApi), &info) && info.dli_fname)
            {
                std::filesystem::path sibling(info.dli_fname);
                sibling.replace_filename("libvkintox_portal.so");
                if (std::filesystem::exists(sibling))
                    module = sibling.string();
            }

            void* handle = dlopen(module.c_str(), RTLD_NOW | RTLD_LOCAL);
            if (!handle)
                return api;

            api.start = reinterpret_cast<PortalStartFn>(dlsym(handle, "vkintox_portal_start"));
            api.poll = reinterpret_cast<PortalPollFn>(dlsym(handle, "vkintox_portal_poll"));
            api.pending = reinterpret_cast<PortalPendingFn>(dlsym(handle, "vkintox_portal_pending"));
            api.freePath = reinterpret_cast<PortalFreeFn>(dlsym(handle, "vkintox_portal_free"));
            if (!api.start || !api.poll || !api.pending || !api.freePath)
                return PortalApi{};
            return api;
        }

        const PortalApi& portalApi()
        {
            static const PortalApi api = loadPortalApi();
            return api;
        }

        bool startPortalDialog(const std::string& title, FileDialogKind kind,
                               const std::vector<std::string>& globFilters,
                               const std::string& suggestedName = {})
        {
            const PortalApi& api = portalApi();
            if (!api.start)
                return false;

            std::vector<const char*> filters;
            filters.reserve(globFilters.size());
            for (const std::string& filter : globFilters)
                filters.push_back(filter.c_str());

            return api.start(title.c_str(), static_cast<int>(kind),
                             filters.empty() ? nullptr : filters.data(),
                             static_cast<int>(filters.size()),
                             suggestedName.c_str());
        }
    } // anonymous namespace
#endif

    bool startOpenFileDialog(const std::string& title, const std::vector<std::string>& globFilters)
    {
#ifdef VKINTOX_HAVE_GIO
        return startPortalDialog(title, FileDialogKind::OpenFile, globFilters);
#else
        (void)title;
        (void)globFilters;
        return false;
#endif
    }

    bool startOpenDirectoryDialog(const std::string& title)
    {
#ifdef VKINTOX_HAVE_GIO
        return startPortalDialog(title, FileDialogKind::OpenDirectory, {});
#else
        (void)title;
        return false;
#endif
    }

    bool startSaveFileDialog(const std::string& title, const std::vector<std::string>& globFilters,
                             const std::string& suggestedName)
    {
#ifdef VKINTOX_HAVE_GIO
        return startPortalDialog(title, FileDialogKind::SaveFile, globFilters, suggestedName);
#else
        (void)title;
        (void)globFilters;
        (void)suggestedName;
        return false;
#endif
    }

    bool pollFileDialog(FileDialogKind kind, FileDialogResult& outResult, std::string& outPath)
    {
#ifdef VKINTOX_HAVE_GIO
        const PortalApi& api = portalApi();
        if (!api.poll)
            return false;

        int result = 0;
        char* path = nullptr;
        if (!api.poll(static_cast<int>(kind), &result, &path))
            return false;
        if (path)
        {
            outPath = path;
            api.freePath(path);
        }

        switch (result)
        {
            case 1: outResult = FileDialogResult::Success; break;
            case 2: outResult = FileDialogResult::Cancelled; break;
            default: outResult = FileDialogResult::Unavailable; break;
        }
        return true;
#else
        (void)kind;
        (void)outResult;
        (void)outPath;
        return false;
#endif
    }

    bool fileDialogPending()
    {
#ifdef VKINTOX_HAVE_GIO
        const PortalApi& api = portalApi();
        return api.pending ? api.pending() : false;
#else
        return false;
#endif
    }
} // namespace VKIntox
