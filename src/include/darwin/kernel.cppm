module;
#include <crt_externs.h>
#include <libproc.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <sys/clonefile.h>
#include <sys/resource.h>
#include <sys/event.h>
#include <errno.h>
#include <sys/socket.h>
export module sys:kernel;

export using ::kqueue;
export using ::_NSGetEnviron;
export using ::_NSGetExecutablePath;
export using ::fclonefileat;
export using ::mach_timebase_info;
export using ::mach_timebase_info_data_t;
export using ::proc_listpids;
export using ::proc_pid_rusage;
export using ::proc_pidinfo;
export using ::proc_taskinfo;
export using ::rusage_info_t;
export using ::rusage_info_v2;

export namespace sys {
inline auto watch_exit(int queue, int pid) -> int {
    struct kevent event;
    EV_SET(&event, pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, nullptr);
    int rc;
    do {
        rc = ::kevent(queue, &event, 1, nullptr, 0, nullptr);
    } while (rc < 0 && errno == EINTR);
    if (rc < 0 && errno == ESRCH) {
        EV_SET(&event, 1, EVFILT_USER, EV_ADD | EV_ONESHOT, NOTE_TRIGGER, 0, nullptr);
        do {
            rc = ::kevent(queue, &event, 1, nullptr, 0, nullptr);
        } while (rc < 0 && errno == EINTR);
    }
    return rc;
}
inline constexpr auto clone_noownercopy = CLONE_NOOWNERCOPY;
inline constexpr auto kern_success = KERN_SUCCESS;
inline constexpr auto proc_pgrp_only = PROC_PGRP_ONLY;
inline constexpr auto proc_pidtaskinfo = PROC_PIDTASKINFO;
inline constexpr auto rusage_info_v2 = RUSAGE_INFO_V2;
inline constexpr auto so_nosigpipe = SO_NOSIGPIPE;
}
