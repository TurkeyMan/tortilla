// Drive native controls without Accessibility access. build-macos.sh checks
// the resulting index and commit in a disposable repository.
#include "branch/browse_refs.h"
#include "changes/changes_window.h"
#include "changes/commit_window.h"
#include "changes/file_action_window.h"
#include "log/log_model.h"
#include "macos_controls.h"
#include "macos_drag.h"
#include "rebase/rebase_window.h"
#include "settings.h"
#include "ui/diff_window.h"
#include "ui/repo_browser.h"
#include "ui/settings_dialog.h"
#include <cstdio>

namespace
{
// The three tool pickers share a column, even though their labels differ.
bool aligned_pickers(NSView* view, CGFloat x, int& count)
{
    if ([view isKindOfClass:NSPopUpButton.class])
    {
        ++count;
        return NSMinX([view convertRect:view.bounds toView:nil]) == x &&
               NSHeight(view.bounds) >= view.intrinsicContentSize.height;
    }
    for (NSView* child in view.subviews)
        if (!aligned_pickers(child, x, count)) return false;
    return true;
}

bool reorder_and_add(NSTableView* table, const std::filesystem::path& scratch)
{
    auto* source = table.dataSource;
    auto* drag = [TestDrag new];
    drag.draggingPasteboard = [NSPasteboard pasteboardWithUniqueName];
    drag.draggingSource = table;
    auto drop = [&]
    {
        auto info = (id<NSDraggingInfo>)drag;
        auto row = table.numberOfRows;
        return [source tableView:table
                            validateDrop:info
                             proposedRow:row
                   proposedDropOperation:NSTableViewDropAbove] != NSDragOperationNone &&
               [source tableView:table acceptDrop:info row:row dropOperation:NSTableViewDropAbove];
    };
    auto* item = [source tableView:table pasteboardWriterForRow:0];
    if (!item || ![drag.draggingPasteboard writeObjects:@[ item ]] || !drop()) return false;
    if (table.selectedRow != 1) return false;

    drag.draggingSource = nil;
    [drag.draggingPasteboard clearContents];
    NSPasteboardType type = [UTType typeWithMIMEType:@(tortilla::commits_type)].identifier;
    NSData* hash = [NSData dataWithContentsOfFile:@((scratch / "extra").c_str())];
    [drag.draggingPasteboard setData:hash forType:type];
    bool added = drop() && table.numberOfRows == 3;
    [drag.draggingPasteboard releaseGlobally];
    return added;
}

NSButton* checkbox(NSTableView* list, NSInteger row)
{
    return button([list viewAtColumn:0 row:row makeIfNecessary:YES], @"");
}
}  // namespace

int main(int argc, char** argv)
{
    @autoreleasepool
    {
        if (argc != 3) return 1;
        std::filesystem::path scratch = argv[1];
        tortilla::settings::get().use_file(scratch / "window-settings");
        auto loaded = rap::ui::load(argc, argv, {.look = {.row_height = 20}});
        if (!loaded || (*loaded)->backend_name() != "cocoa") return 2;
        auto& ui = **loaded;
        std::string command = argv[2], path = (scratch / "changes").string();
        std::unique_ptr<tortilla::rebase_window> rebase;
        if (command == "rebase" || command == "resolve") path = (scratch / "edit").string();
        std::unique_ptr<tortilla::changes_window> status;
        std::unique_ptr<tortilla::commit_window> commit;
        std::unique_ptr<tortilla::file_action_window> files;
        std::unique_ptr<tortilla::repo_browser> browser;
        std::unique_ptr<tortilla::browse_refs> refs;
        auto done = [&](bool success) { ui.quit(success ? 0 : 3); };
        auto open = [](auto result, auto& window)
        {
            if (!result)
            {
                std::fprintf(stderr, "%s\n", result.error().c_str());
                return false;
            }
            window = std::move(*result);
            return true;
        };
        if (command == "rebase")
        {
            if (!open(tortilla::rebase_window::open(ui, path, "main"), rebase)) return 4;
            rebase->on_closed([&] { ui.quit(); });
            rebase->show();
        }
        else if (command == "browser")
        {
            if (!open(tortilla::repo_browser::open(ui, path), browser)) return 4;
            browser->on_closed([&] { ui.quit(); });
            browser->show();
        }
        else if (command == "refs")
        {
            if (!open(tortilla::browse_refs::open(ui, path, {.check = true}), refs)) return 4;
            refs->on_checked([&](auto names)
                             { done(names == std::vector<std::string>{"refs/heads/topic/test"}); });
            refs->show();
        }
        else if (command == "settings" || command == "cancel")
        {
            tortilla::show_settings(ui, nullptr, path, tortilla::settings_page::general, {}, [&]
                                    { done(tortilla::appearance() == rap::color_scheme::light); });
        }
        else if (command == "status")
        {
            if (!open(tortilla::changes_window::open(ui, {path}), status)) return 4;
            status->on_closed([&] { ui.quit(); });
            status->show();
        }
        else if (command == "diff")
            tortilla::show_unified_diff(ui, "Changes", path, {"diff", "HEAD"}, [&] { ui.quit(); });
        else if (command == "commit")
        {
            if (!open(tortilla::commit_window::open(ui, {path}), commit)) return 4;
            commit->on_closed(done);
            commit->show();
        }
        else if (command == "add" || command == "revert" || command == "resolve")
        {
            auto action = command == "resolve" ? tortilla::file_action::resolve
                          : command == "add"   ? tortilla::file_action::add
                                               : tortilla::file_action::revert;
            if (!open(tortilla::file_action_window::open(ui, action, {path}), files)) return 4;
            files->on_closed(done);
            files->show();
        }
        else
            return 1;
        NSInteger page = 0;
        bool submitted = false;
        auto timeout = ui.timer(12000, false,
                                [&]
                                {
                                    std::fprintf(stderr, "Timed out in %s (%s)\n", command.c_str(),
                                                 submitted ? "progress" : "window");
                                    ui.quit(5);
                                });
        auto poll = ui.timer(
            100, true,
            [&]
            {
                auto* w = NSApp.orderedWindows.firstObject;
                auto* root = (w.attachedSheet ?: w).contentView;
                if (command == "settings" || command == "cancel")
                {
                    auto* tabs = find_view<NSSegmentedControl>(root, NSSegmentedControl.class);
                    if (!tabs) return;
                    if (tabs.segmentCount != 6 || root.frame.size.height < 500) return ui.quit(12);
                    if (page == 0)
                    {
                        auto* popup = find_view<NSPopUpButton>(
                            root, NSPopUpButton.class,
                            command == "settings" ? @"Follow system" : @"Light");
                        if (!popup) return ui.quit(13);
                        [popup selectItemWithTitle:command == "settings" ? @"Light" : @"Dark"];
                        [popup sendAction:popup.action to:popup.target];
                    }
                    if (page == 1 && !button(root, @"Finder Extensions...").enabled)
                        return ui.quit(21);
                    if (page == 2)
                    {
                        auto* choice = find_view<NSPopUpButton>(root, NSPopUpButton.class);
                        auto* grid = find_view<NSGridView>(root, NSGridView.class);
                        int count = 0;
                        auto x = NSMinX([choice convertRect:choice.bounds toView:nil]);
                        if (!aligned_pickers(root, x, count) || count != 3) return ui.quit(22);
                        auto* row = [grid rowAtIndex:1];
                        if (!row.hidden) return ui.quit(17);
                        [choice selectItemWithTitle:@"Custom..."];
                        [choice sendAction:choice.action to:choice.target];
                        if (row.hidden) return ui.quit(18);
                        [choice selectItemAtIndex:0];
                        [choice sendAction:choice.action to:choice.target];
                        if (!row.hidden) return ui.quit(19);
                    }
                    if (++page < tabs.segmentCount && command == "settings")
                    {
                        tabs.selectedSegment = page;
                        [tabs sendAction:tabs.action to:tabs.target];
                        return;
                    }
                    [button(root, command == "settings" ? @"OK" : @"Cancel") performClick:nil];
                    return;
                }
                if (rebase)
                {
                    auto* tabs = find_view<NSSegmentedControl>(root, NSSegmentedControl.class);
                    if (submitted)
                    {
                        auto* finish = button(root, @"Done");
                        if (!finish.enabled) return;
                        if (tabs.segmentCount != 1) return ui.quit(20);
                        [finish performClick:nil];
                        return;
                    }
                    auto* list = find_view<NSTableView>(root, NSTableView.class);
                    auto* start = button(root, @"Start Rebase");
                    if (!start.enabled || list.numberOfRows != 2) return;
                    if (tabs.segmentCount != 2 || !reorder_and_add(list, scratch))
                        return ui.quit(19);
                    submitted = true;
                    [start performClick:nil];
                    return;
                }
                if (submitted)
                {
                    auto* close = button(root, @"Close");
                    if (close.enabled) [close performClick:nil];
                    return;
                }
                auto* text = find_view<NSTextView>(root, NSTextView.class);
                if (command == "diff")
                {
                    auto* raw = button(root, @"Raw patch");
                    if (!raw || raw.hiddenOrHasHiddenAncestor) return;
                    for (NSString* title in @[ @"Wrap lines", @"Ignore whitespace" ])
                    {
                        auto* option = button(root, title);
                        bool visible = option && !option.hiddenOrHasHiddenAncestor;
                        if (visible != (raw.state == NSControlStateValueOff)) return ui.quit(27);
                    }
                    if (raw.state == NSControlStateValueOff)
                    {
                        auto* view = find_view<NSView>(root, NSClassFromString(@"RAPCanvas"));
                        if (!view || view.hiddenOrHasHiddenAncestor || view.bounds.size.height < 20)
                            return ui.quit(26);
                        [raw performClick:nil];
                        return;
                    }
                    if (!text || ![text.string containsString:@"+updated 🥑"]) return;
                    if (!text.enclosingScrollView.hasHorizontalScroller) return ui.quit(6);
                    auto hunk = [text.string rangeOfString:@"@@"];
                    if (hunk.location == NSNotFound) return ui.quit(22);
                    NSColor* ink = [text.textStorage attribute:NSForegroundColorAttributeName
                                                       atIndex:hunk.location
                                                effectiveRange:nil];
                    auto brightness = [&](rap::color_scheme scheme)
                    {
                        ui.set_color_scheme(scheme);
                        __block CGFloat green = 0;
                        [text.effectiveAppearance performAsCurrentDrawingAppearance:^{
                          green =
                              [ink colorUsingColorSpace:NSColorSpace.sRGBColorSpace].greenComponent;
                        }];
                        return green;
                    };
                    auto light = brightness(rap::color_scheme::light);
                    auto dark = brightness(rap::color_scheme::dark);
                    if (!getenv("RAPPORT_THEME") && dark - light < 0.2) return ui.quit(23);
                    ui.set_color_scheme(rap::color_scheme::system);
                    auto* edit = [NSApp.mainMenu itemWithTitle:@"Edit"].submenu;
                    [edit update];
                    if ([edit itemWithTitle:@"Find Next"].enabled ||
                        ![NSApp.mainMenu performKeyEquivalent:command_key(w, @"f")])
                        return ui.quit(24);
                    if (![w.firstResponder isKindOfClass:NSTextView.class] ||
                        ![(NSTextView*)w.firstResponder isFieldEditor])
                        return ui.quit(25);
                    [w performClose:nil];
                    return;
                }
                auto* list = find_view<NSTableView>(root, NSTableView.class);
                if (!list.numberOfRows) return;
                if (list.visibleRect.size.height < 20) return ui.quit(7);
                if (browser || refs)
                {
                    auto* tree = find_view<NSOutlineView>(root, NSOutlineView.class);
                    if (tree.numberOfRows < 2) return;
                    [tree expandItem:[tree itemAtRow:1]];
                    if (tree.numberOfRows < 3) return ui.quit(14);
                    [tree selectRowIndexes:[NSIndexSet indexSetWithIndex:2]
                        byExtendingSelection:NO];
                    auto* cell = (NSTableCellView*)[list viewAtColumn:0 row:0 makeIfNecessary:YES];
                    if (list.numberOfRows != 1 ||
                        ![cell.textField.stringValue
                            isEqualToString:browser ? @"file.txt" : @"test"])
                        return ui.quit(15);
                    if (browser)
                        [w performClose:nil];
                    else
                    {
                        [checkbox(tree, 2) performClick:nil];
                        if (checkbox(tree, 1).state != NSControlStateValueMixed) return ui.quit(16);
                        [button(root, @"OK") performClick:nil];
                    }
                    return;
                }
                if (status)
                {
                    if (list.numberOfRows != 3) return;
                    [w performClose:nil];
                    return;
                }
                auto* first = checkbox(list, 0);
                if (!first) return ui.quit(8);
                if (command == "add")
                {
                    if (list.numberOfRows != 2) return;
                    [list selectRowIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, 2)]
                        byExtendingSelection:NO];
                    [first performClick:nil];
                    if (button(root, @"OK").enabled) return ui.quit(9);
                    [list selectRowIndexes:[NSIndexSet indexSetWithIndex:0]
                        byExtendingSelection:NO];
                    [list keyDown:[NSEvent keyEventWithType:NSEventTypeKeyDown
                                                         location:NSZeroPoint
                                                    modifierFlags:0
                                                        timestamp:0
                                                     windowNumber:w.windowNumber
                                                          context:nil
                                                       characters:@" "
                                      charactersIgnoringModifiers:@" "
                                                        isARepeat:NO
                                                          keyCode:49]];
                }
                if (commit)
                {
                    if (!text || !text.editable) return ui.quit(10);
                    [text insertText:@"Native commit" replacementRange:NSMakeRange(0, 0)];
                }
                auto* ok = button(root, commit ? @"Commit" : @"OK");
                if (!ok.enabled) return ui.quit(11);
                submitted = true;
                if (commit)
                {
                    [w makeFirstResponder:text];
                    if (![w performKeyEquivalent:command_key(w, @"\r")]) return ui.quit(26);
                }
                else
                    [ok performClick:nil];
            });
        return ui.run();
    }
}
