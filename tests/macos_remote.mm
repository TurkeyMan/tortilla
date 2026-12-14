// Drive the same AppKit dialogs that the command line and the log open.
// The caller provides a disposable repository and checks Git's results.
#include "branch/create_ref_dialog.h"
#include "branch/merge_dialog.h"
#include "branch/switch_dialog.h"
#include "macos_controls.h"
#include "remote/clone_dialog.h"
#include "remote/pull_fetch_dialog.h"
#include "remote/push_dialog.h"
#include "settings.h"
#include "ui/askpass.h"
#include "ui/windows.h"

#include <cstdio>

namespace
{
NSTextField* input(NSView* view)
{
    if ([view isKindOfClass:NSTextField.class] && [(NSTextField*)view isEditable])
        return (NSTextField*)view;
    for (NSView* child in view.subviews)
        if (auto* field = input(child)) return field;
    return nil;
}

bool open_dialog(rap::ui& ui, const std::filesystem::path& scratch, const std::string& command)
{
    using namespace tortilla;
    const auto path = (scratch / "origin").string();
    auto show = [](auto opened)
    {
        if (!opened)
        {
            std::fprintf(stderr, "%s\n", opened.error().c_str());
            return false;
        }
        windows::keep(std::move(*opened));
        return true;
    };
    if (command == "clone")
    {
        windows::keep(clone_dialog::open(ui, scratch.string(), (scratch / "origin.git").string()));
        return true;
    }
    if (command == "fetch" || command == "pull")
        return show(pull_fetch_dialog::open(ui, path, command == "pull"));
    if (command == "push") return show(push_dialog::open(ui, path));
    if (command == "branch" || command == "tag")
        return show(create_ref_dialog::open(ui, path, command == "tag"));
    if (command == "switch") return show(switch_dialog::open(ui, path));
    if (command == "merge") return show(merge_dialog::open(ui, path, "topic"));
    if (command == "mergeabort") return show(abort_merge_dialog::open(ui, path));
    return false;
}
}  // namespace

int main(int argc, char** argv)
{
    @autoreleasepool
    {
        if (argc != 3) return 1;
        const std::filesystem::path scratch = argv[1];
        const std::string command = argv[2];
        tortilla::settings::get().use_file(scratch / "remote-settings");
        auto loaded = rap::ui::load(argc, argv);
        if (!loaded || (*loaded)->backend_name() != "cocoa") return 2;
        auto& ui = **loaded;
        bool submitted = false;
        auto timeout = ui.timer(15000, false,
                                [&]
                                {
                                    std::fprintf(stderr, "Timeout in %s (%s)\n", command.c_str(),
                                                 submitted ? "progress" : "dialog");
                                    std::exit(3);
                                });
        auto drive = ui.timer(
            100, true,
            [&]
            {
                auto* window = NSApp.modalWindow ?: NSApp.orderedWindows.firstObject;
                if (!window) return;
                auto* root = window.contentView;
                if (submitted)
                {
                    auto* close = button(root, @"Close");
                    if (!close.enabled) return;
                    auto* output = find_view<NSTextView>(root, NSTextView.class);
                    if (!output || ![output.string containsString:@"Success ("])
                    {
                        std::fprintf(stderr, "%s failed: %s\n", command.c_str(),
                                     output.string.UTF8String);
                        return ui.quit(4);
                    }
                    [close performClick:nil];
                    return;
                }
                if (command == "host")
                {
                    [button(root, @"No") performClick:nil];
                    return;
                }
                if (command == "username" || command == "password" || command == "cancel")
                {
                    auto* field = input(root);
                    if (!field ||
                        [field isKindOfClass:NSSecureTextField.class] != (command != "username"))
                        std::exit(5);
                    field.stringValue = @"test answer";
                    [button(root, command == "cancel" ? @"Cancel" : @"OK") performClick:nil];
                    return;
                }
                auto* ok = button(root, @"OK");
                if (!ok.enabled) return;
                if (command == "branch" || command == "tag")
                {
                    auto* kind = find_view<NSPopUpButton>(root, NSPopUpButton.class);
                    if (kind.bounds.size.width < 40) return ui.quit(6);
                    input(root).stringValue = command == "tag" ? @"v1" : @"topic";
                }
                if (command == "switch")
                {
                    auto* combo = find_view<NSComboBox>(root, NSComboBox.class);
                    [combo selectItemWithObjectValue:@"topic"];
                    if (![combo.stringValue isEqualToString:@"topic"]) return ui.quit(7);
                }
                if (command == "clone")
                {
                    auto* stepper = find_view<NSStepper>(root, NSStepper.class);
                    auto* depth = button(root, @"Depth");
                    if (!stepper || stepper.enabled) return ui.quit(8);
                    [depth performClick:nil];
                    if (!stepper.enabled) return ui.quit(9);
                    [depth performClick:nil];
                }
                submitted = true;
                [ok performClick:nil];
            });
        if (command == "password" || command == "cancel")
            return tortilla::run_askpass(ui, "Password for test:");
        if (command == "username") return tortilla::run_askpass(ui, "Username for test:");
        if (command == "host") return tortilla::run_askpass(ui, "Trust test host (yes/no)?");
        tortilla::windows::init(ui);
        if (!open_dialog(ui, scratch, command)) return 10;
        int status = ui.run();
        tortilla::windows::shutdown();
        return status;
    }
}
