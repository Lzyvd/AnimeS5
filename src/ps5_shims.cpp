// AnimeS5 - PS5 platform shims.
//
// borealis calls a notification hook by a fixed name when the application hits
// a fatal error. The console has no stderr to show it on, so the message goes
// to the system notification the console draws over the game.

#include <cstdio>
#include <cstring>

#ifdef PS5

extern "C" int sceKernelSendNotificationRequest(int unk, void* request, size_t size, int flags);

namespace {

/// The layout the console's notification API takes.
struct NotificationRequest {
    char message[1024];
    int type;
    int iconId;
    int soundId;
    int priority;
    int align;
    char padding[8];
};

}  // namespace

/// Shows `message` as a system notification. The name is fixed by the UI
/// framework this application is built on.
///
/// The definition is weak: the native title links its own copy beside it, and
/// the title's version has to win.
extern "C" __attribute__((weak)) void wiliwili_ps5_notify(const char* message) {
    if (message == nullptr) return;
    NotificationRequest request;
    std::memset(&request, 0, sizeof(request));
    std::snprintf(request.message, sizeof(request.message), "%s", message);
    (void)sceKernelSendNotificationRequest(0, &request, sizeof(request), 0);
}

#endif  // PS5
