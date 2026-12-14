// Drive the actual welcome dialog in-process, without Accessibility permission.
#include "macos_controls.h"
#include "ui/welcome_window.h"

int main(int argc, char** argv)
{
    @autoreleasepool
    {
        if (argc != 2) return 1;
        auto ui = rap::ui::load(argc, argv);
        if (!ui || (*ui)->backend_name() != "cocoa") return 2;
        auto welcome = tortilla::welcome_window::open(**ui);
        bool closed = false;
        welcome->on_closed(
            [&]
            {
                closed = true;
                (*ui)->quit();
            });
        welcome->show();
        auto timeout = (*ui)->timer(5000, false, [&] { (*ui)->quit(3); });
        auto check = (*ui)->timer(
            300, false,
            [&]
            {
                NSView* content = NSApp.orderedWindows.firstObject.contentView;
                if (![button(content, @"Open repository...") isEnabled] ||
                    ![button(content, @"Clone...") isEnabled] ||
                    ![button(content, @"Settings...") isEnabled] || !(*ui)->save_snapshot(argv[1]))
                    return (*ui)->quit(4);
                auto* app = [NSApp.mainMenu itemAtIndex:0].submenu;
                auto* file = [NSApp.mainMenu itemWithTitle:@"File"].submenu;
                if (![[app itemWithTitle:@"Settings…"].keyEquivalent isEqual:@","] ||
                    ![[file itemWithTitle:@"Open Repository…"].keyEquivalent isEqual:@"o"])
                    return (*ui)->quit(6);
                [button(content, @"Close") performClick:nil];
            });
        int status = (*ui)->run();
        return status ? status : closed ? 0 : 5;
    }
}
