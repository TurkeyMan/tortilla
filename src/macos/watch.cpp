#include <rapport/sys.h>

#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>

namespace fs = std::filesystem;

namespace rap::sys
{

struct directory_watch::impl
{
    fs::path root;
    bool recursive;
    std::function<void(watch_batch)> changed;
    dispatch_queue_t queue = dispatch_queue_create("org.tortilla.watch", DISPATCH_QUEUE_SERIAL);
    FSEventStreamRef stream = nullptr;
    bool started = false;

    ~impl()
    {
        if (stream)
        {
            if (started) FSEventStreamStop(stream);
            FSEventStreamInvalidate(stream);
            // Finish in-flight callbacks before freeing their context.
            dispatch_sync_f(queue, nullptr, [](void*) {});
            FSEventStreamRelease(stream);
        }
        dispatch_release(queue);
    }

    static void receive(ConstFSEventStreamRef, void* context, size_t count, void* paths,
                        const FSEventStreamEventFlags flags[], const FSEventStreamEventId[])
    {
        auto& self = *static_cast<impl*>(context);
        watch_batch batch;
        for (size_t n = 0; n < count; ++n)
        {
            if (flags[n] & kFSEventStreamEventFlagMustScanSubDirs) batch.overflow = true;
            fs::path path(static_cast<char**>(paths)[n]);
            if (!self.recursive && path.parent_path() != self.root) continue;
            using kind = file_event::kind;
            // FSEvents reports rename endpoints separately. Both invalidate
            // Tortilla's cached state, even when a pair can't be recovered.
            auto what = kind::modified;
            if (flags[n] & kFSEventStreamEventFlagItemRemoved) what = kind::removed;
            else if (flags[n] & kFSEventStreamEventFlagItemCreated) what = kind::added;
            batch.events.push_back({what, std::move(path), {}});
        }
        if (batch.overflow || !batch.events.empty()) self.changed(std::move(batch));
    }
};

std::expected<std::unique_ptr<directory_watch>, std::string>
directory_watch::start(const fs::path& folder, const watch_options& options,
                       std::function<void(watch_batch)> changed)
{
    auto i = std::make_unique<impl>();
    std::error_code ec;
    i->root = fs::canonical(folder, ec);
    if (ec || !fs::is_directory(i->root, ec)) return std::unexpected("can't watch " + folder.string());
    i->recursive = options.recursive;
    i->changed = std::move(changed);
    CFStringRef path = CFStringCreateWithFileSystemRepresentation(nullptr, i->root.c_str());
    if (!path) return std::unexpected("invalid path " + folder.string());
    const void* paths[] = {path};
    CFArrayRef roots = CFArrayCreate(nullptr, paths, 1, &kCFTypeArrayCallBacks);
    FSEventStreamContext context{0, i.get(), nullptr, nullptr, nullptr};
    i->stream = FSEventStreamCreate(nullptr, impl::receive, &context, roots, kFSEventStreamEventIdSinceNow,
                                    std::chrono::duration<double>(options.settle).count(),
                                    kFSEventStreamCreateFlagFileEvents);
    CFRelease(roots);
    CFRelease(path);
    if (!i->stream) return std::unexpected("can't create FSEvents stream");
    FSEventStreamSetDispatchQueue(i->stream, i->queue);
    i->started = FSEventStreamStart(i->stream);
    if (!i->started) return std::unexpected("can't start FSEvents for " + folder.string());
    return std::unique_ptr<directory_watch>(new directory_watch(std::move(i)));
}

directory_watch::directory_watch(std::unique_ptr<impl> i) : impl_(std::move(i)) {}
directory_watch::~directory_watch() = default;

}  // namespace rap::sys
