module;
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <stdio.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
export module sys;
export import :kernel;

export using ::accept;
export using ::access;
export using ::addrinfo;
export using ::bind;
export using ::chdir;
export using ::chown;
export using ::close;
export using ::closedir;
export using ::connect;
export using ::dup2;
export using ::DIR;
export using ::execlp;
export using ::execvp;
export using ::fchmod;
export using ::fcntl;
export using ::fdopendir;
export using ::flock;
export using ::fork;
export using ::freeaddrinfo;
export using ::fileno;
export using ::fstat;
export using ::fstatat;
export using ::fsync;
export using ::ftruncate;
export using ::futimens;
export using ::getaddrinfo;
export using ::gai_strerror;
export using ::getdtablesize;
export using ::geteuid;
export using ::gethostname;
export using ::getnameinfo;
export using ::getpgid;
export using ::getpid;
export using ::getppid;
export using ::getrusage;
export using ::getsockname;
export using ::getsockopt;
export using ::getuid;
export using ::htons;
export using ::in_addr;
export using ::inet_ntop;
export using ::inet_pton;
export using ::ioctl;
export using ::kill;
export using ::lchown;
export using ::listen;
export using ::lseek;
export using ::lstat;
export using ::mkdir;
export using ::mmap;
export using ::mode_t;
export using ::munmap;
export using ::ntohs;
export using ::off_t;
export using ::open;
export using ::openat;
export using ::pause;
export using ::pid_t;
export using ::pipe;
export using ::poll;
export using ::pollfd;
export using ::pthread_kill;
export using ::pthread_self;
export using ::pthread_sigmask;
export using ::read;
export using ::readdir;
export using ::recv;
export using ::rlimit;
export using ::rusage;
export using ::send;
export using ::sendto;
export using ::setenv;
export using ::setpgid;
export using ::setrlimit;
export using ::setsockopt;
export using ::shutdown;
export using ::sigaddset;
export using ::sigemptyset;
export using ::siginfo_t;
export using ::sigset_t;
export using ::sigwait;
export using ::sockaddr;
export using ::sockaddr_in;
export using ::sockaddr_un;
export using ::socket;
export using ::socketpair;
export using ::socklen_t;
export using ::ssize_t;
export using ::stat;
export using ::sync;
export using ::sysconf;
export using ::timespec;
export using ::uname;
export using ::utsname;
export using ::wait;
export using ::waitid;
export using ::waitpid;
export using ::write;

export namespace sys {
inline constexpr auto af_inet = AF_INET;
inline constexpr auto af_inet6 = AF_INET6;
inline constexpr auto af_unix = AF_UNIX;
inline constexpr auto af_unspec = AF_UNSPEC;
inline constexpr auto at_fdcwd = AT_FDCWD;
inline constexpr auto at_symlink_nofollow = AT_SYMLINK_NOFOLLOW;
inline constexpr auto eagain = EAGAIN;
inline constexpr auto eexist = EEXIST;
inline constexpr auto einprogress = EINPROGRESS;
inline constexpr auto eintr = EINTR;
inline constexpr auto einval = EINVAL;
inline constexpr auto eloop = ELOOP;
inline constexpr auto enoent = ENOENT;
inline constexpr auto enospc = ENOSPC;
inline constexpr auto enosys = ENOSYS;
inline constexpr auto enotdir = ENOTDIR;
inline constexpr auto enotsup = ENOTSUP;
inline constexpr auto enotty = ENOTTY;
inline constexpr auto eopnotsupp = EOPNOTSUPP;
inline constexpr auto erofs = EROFS;
inline constexpr auto ewouldblock = EWOULDBLOCK;
inline constexpr auto exdev = EXDEV;
inline constexpr auto fd_cloexec = FD_CLOEXEC;
inline constexpr auto f_getfl = F_GETFL;
inline constexpr auto f_setfd = F_SETFD;
inline constexpr auto f_setfl = F_SETFL;
inline constexpr auto inet_addrstrlen = INET_ADDRSTRLEN;
inline constexpr auto lock_ex = LOCK_EX;
inline constexpr auto lock_nb = LOCK_NB;
inline constexpr auto ni_maxhost = NI_MAXHOST;
inline constexpr auto ni_numerichost = NI_NUMERICHOST;
inline constexpr auto map_private = MAP_PRIVATE;
inline constexpr auto o_append = O_APPEND;
inline constexpr auto o_cloexec = O_CLOEXEC;
inline constexpr auto o_creat = O_CREAT;
inline constexpr auto o_directory = O_DIRECTORY;
inline constexpr auto o_excl = O_EXCL;
inline constexpr auto o_nofollow = O_NOFOLLOW;
inline constexpr auto o_nonblock = O_NONBLOCK;
inline constexpr auto o_rdonly = O_RDONLY;
inline constexpr auto o_rdwr = O_RDWR;
inline constexpr auto o_trunc = O_TRUNC;
inline constexpr auto o_wronly = O_WRONLY;
inline constexpr auto pollin = POLLIN;
inline constexpr auto pollout = POLLOUT;
inline constexpr auto prot_read = PROT_READ;
inline constexpr auto p_pid = P_PID;
inline constexpr auto rlimit_as = RLIMIT_AS;
inline constexpr auto rlimit_cpu = RLIMIT_CPU;
inline constexpr auto rusage_children = RUSAGE_CHILDREN;
inline constexpr auto rusage_self = RUSAGE_SELF;
inline constexpr auto r_ok = R_OK;
inline constexpr auto seek_set = SEEK_SET;
inline constexpr auto shut_wr = SHUT_WR;
inline constexpr auto sigint = SIGINT;
inline constexpr auto sigkill = SIGKILL;
inline constexpr auto sigterm = SIGTERM;
inline constexpr auto sig_block = SIG_BLOCK;
inline constexpr auto sig_setmask = SIG_SETMASK;
inline constexpr auto sock_dgram = SOCK_DGRAM;
inline constexpr auto sock_stream = SOCK_STREAM;
inline constexpr auto sol_socket = SOL_SOCKET;
inline constexpr auto so_error = SO_ERROR;
inline constexpr auto stderr_fileno = STDERR_FILENO;
inline constexpr auto stdin_fileno = STDIN_FILENO;
inline constexpr auto stdout_fileno = STDOUT_FILENO;
inline constexpr auto utime_now = UTIME_NOW;
inline constexpr auto utime_omit = UTIME_OMIT;
inline constexpr auto wexited = WEXITED;
inline constexpr auto wnohang = WNOHANG;
inline constexpr auto wnowait = WNOWAIT;
inline constexpr auto x_ok = X_OK;
inline constexpr auto sc_clk_tck = _SC_CLK_TCK;
inline constexpr auto sc_pagesize = _SC_PAGESIZE;
inline void* const map_failed = MAP_FAILED;

inline auto error() noexcept -> int& { return errno; }
inline auto s_isreg(mode_t mode) noexcept -> bool { return S_ISREG(mode); }
inline auto s_isdir(mode_t mode) noexcept -> bool { return S_ISDIR(mode); }
inline auto s_ischr(mode_t mode) noexcept -> bool { return S_ISCHR(mode); }
inline auto s_isblk(mode_t mode) noexcept -> bool { return S_ISBLK(mode); }
inline auto wifexited(int status) noexcept -> bool { return WIFEXITED(status); }
inline auto wexitstatus(int status) noexcept -> int { return WEXITSTATUS(status); }
inline auto wifsignaled(int status) noexcept -> bool { return WIFSIGNALED(status); }
inline auto wtermsig(int status) noexcept -> int { return WTERMSIG(status); }
inline auto si_pid_of(const siginfo_t& info) noexcept -> pid_t { return info.si_pid; }
}
