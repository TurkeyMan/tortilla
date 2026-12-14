#include "tool_discovery.h"

#include "util/programs.h"

#include <rapport/sys.h>

#include <filesystem>
#include <string_view>
#include <system_error>
#ifdef __APPLE__
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace tortilla
{

std::vector<std::string> install_candidates(std::initializer_list<const char*> relative,
                                            const char* on_path)
{
    std::vector<std::string> out;
    for (const std::string& root : install_roots())
        for (const char* r : relative)
            out.push_back(rap::sys::path_to_utf8(rap::sys::path_from_utf8(root) / r));
    if (on_path) out.push_back(on_path);
    return out;
}

std::vector<jetbrains_ide> jetbrains_ides()
{
    std::vector<jetbrains_ide> out;
    for (const std::string& root : install_roots())
    {
        std::error_code ec;
        for (const auto& ide :
             fs::directory_iterator(rap::sys::path_from_utf8(root + "\\JetBrains"), ec))
            for (const char* launcher :
                 {"idea64.exe", "clion64.exe", "rider64.exe", "pycharm64.exe", "webstorm64.exe",
                  "goland64.exe", "phpstorm64.exe", "rustrover64.exe"})
            {
                const fs::path exe = ide.path() / "bin" / launcher;
                if (fs::is_regular_file(exe, ec))
                    out.push_back({rap::sys::path_to_utf8(ide.path().filename()),
                                   rap::sys::path_to_utf8(exe)});
            }
    }
    return out;
}

#ifdef __APPLE__
// Use the bundled command-line tools even if the user hasn't installed
// their shortcuts on PATH.
static std::string mac_program(const std::string& name)
{
    static constexpr struct
    {
        std::string_view command;
        const char* app;
        const char* launcher;
    } tools[] = {
        {"opendiff", "Xcode", "Developer/usr/bin/opendiff"},
        {"ksdiff", "Kaleidoscope", "MacOS/ksdiff"},
        {"code", "Visual Studio Code", "Resources/app/bin/code"},
        {"smerge", "Sublime Merge", "SharedSupport/bin/smerge"},
        {"bcomp", "Beyond Compare", "MacOS/bcomp"},
        {"meld", "Meld", "MacOS/Meld"},
        {"kdiff3", "kdiff3", "MacOS/kdiff3"},
        {"p4merge", "p4merge", "MacOS/p4merge"},
    };
    auto executable = [](const fs::path& file)
    {
        std::error_code ec;
        return fs::is_regular_file(file, ec) && access(file.c_str(), X_OK) == 0;
    };
    for (const auto& tool : tools)
    {
        if (tool.command != name) continue;
        const std::string app = tool.app, prefix = app + " ";
        const auto launcher = fs::path("Contents") / tool.launcher;
        for (const auto& root : install_roots())
        {
            const auto file = fs::path(root) / (app + ".app") / launcher;
            if (executable(file)) return file.string();

            // Finder numbers copies, e.g. "Beyond Compare 2.app".
            std::error_code ec;
            for (fs::directory_iterator it(root, ec); !ec && it != fs::directory_iterator{};
                 it.increment(ec))
            {
                const auto& path = it->path();
                if (path.extension() != ".app") continue;
                const auto stem = path.stem().string();
                if (!stem.starts_with(prefix)) continue;
                const auto number = std::string_view(stem).substr(prefix.size());
                if (number.empty() || number.find_first_not_of("0123456789") != number.npos)
                    continue;
                if (executable(path / launcher)) return (path / launcher).string();
            }
        }
    }
    // The /usr/bin shim exists even on Macs without Xcode or FileMerge.
    const auto path = find_program(name);
    return path != "/usr/bin/opendiff" && executable(path) ? name : "";
}
#endif

std::string installed_program(const std::vector<std::string>& programs)
{
    for (const auto& name : programs)
    {
#ifdef __APPLE__
        const auto program = mac_program(name);
        if (program.empty()) continue;
#else
        const auto& program = name;
        if (find_program(program).empty()) continue;
#endif
        return program.find(' ') != std::string::npos ? "\"" + program + "\"" : program;
    }
    return {};
}

std::string flatpak_command(const char* app)
{
#ifdef _WIN32
    (void)app;
    return {};
#else
    std::error_code ec;
    const std::string home = rap::sys::env("HOME").value_or("");
    for (const std::string dir :
         {home + "/.local/share/flatpak/app/", std::string("/var/lib/flatpak/app/")})
        if (fs::is_directory(dir + app, ec)) return std::string("flatpak run ") + app;
    return {};
#endif
}

}  // namespace tortilla
