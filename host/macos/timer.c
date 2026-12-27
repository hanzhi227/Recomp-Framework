// host/timer.h on macOS: a libdispatch timer source on the user-interactive global queue, with no leeway (strict),
// so a timer fires as close to its due time as the system allows.
#include <dispatch/dispatch.h>
#include <sys/event.h>
#include <time.h>
#include <unistd.h>
#include "host/timer.h"

HostTimer *host_timer_start(uint64_t delay_ns, uint64_t period_ns, void (*fire)(void *context), void *context) {
    dispatch_queue_t queue = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
    dispatch_source_t source = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, DISPATCH_TIMER_STRICT, queue);
    dispatch_set_context(source, context);
    dispatch_source_set_event_handler_f(source, fire);
    uint64_t interval = period_ns ? period_ns : DISPATCH_TIME_FOREVER;
    dispatch_source_set_timer(source, dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay_ns), interval, 0);
    dispatch_resume(source);
    return (HostTimer *)source;
}

void host_timer_stop(HostTimer *timer) {
    dispatch_source_t source = (dispatch_source_t)timer;
    dispatch_source_cancel(source);
    dispatch_release(source);
}

void host_sleep_exact(uint64_t ns) {
    int queue = kqueue();
    struct kevent64_s timer;
    EV_SET64(&timer, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT, NOTE_NSECONDS | NOTE_CRITICAL, (int64_t)ns, 0, 0, 0);
    uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + ns;
    if (queue < 0 || kevent64(queue, &timer, 1, &timer, 1, 0, NULL) < 0 || (timer.flags & EV_ERROR)) {
        uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        uint64_t left = end > now ? end - now : 0;   // a signal can end the wait halfway
        struct timespec plain = { (time_t)(left / 1000000000), (long)(left % 1000000000) };
        nanosleep(&plain, NULL);
    }
    if (queue >= 0)
        close(queue);
}
