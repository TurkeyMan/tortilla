#pragma once

#import <AppKit/AppKit.h>

namespace
{
template <class T>
T* find_view(NSView* view, Class type, NSString* title = nil)
{
    if (type == NSTableView.class && [view isKindOfClass:NSOutlineView.class]) return nil;
    if ([view isKindOfClass:type] && (!title || [[(NSButton*)view title] isEqualToString:title]))
        return (T*)view;
    for (NSView* child in view.subviews)
        if (auto* found = find_view<T>(child, type, title)) return found;
    return nil;
}
inline NSEvent* command_key(NSWindow* window, NSString* key)
{
    return [NSEvent keyEventWithType:NSEventTypeKeyDown
                            location:NSZeroPoint
                       modifierFlags:NSEventModifierFlagCommand
                           timestamp:0
                        windowNumber:window.windowNumber
                             context:nil
                          characters:key
         charactersIgnoringModifiers:key
                           isARepeat:NO
                             keyCode:0];
}

inline NSButton* button(NSView* view, NSString* name)
{
    return find_view<NSButton>(view, NSButton.class, name);
}
}  // namespace
