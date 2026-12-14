module;
#include <elf.h>
#include <malloc.h>
#include <sched.h>
#include <fcntl.h>
#include <unistd.h>
#include <linux/fs.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <pthread.h>
export module sys:kernel;

export using ::Elf64_Ehdr;
export using ::Elf64_Phdr;
export using ::cpu_set_t;
export using ::environ;
export using ::mallinfo2;
export using ::mount;
export using ::pipe2;
export using ::prctl;
export using ::pthread_setaffinity_np;
export using ::statx;
export using ::syncfs;
export using ::syscall;
export using ::unshare;

export namespace sys {
inline constexpr auto af_netlink = AF_NETLINK;
inline constexpr auto at_no_automount = AT_NO_AUTOMOUNT;
inline constexpr auto blkgetsize64 = BLKGETSIZE64;
inline constexpr auto clone_newcgroup = CLONE_NEWCGROUP;
inline constexpr auto clone_newipc = CLONE_NEWIPC;
inline constexpr auto clone_newnet = CLONE_NEWNET;
inline constexpr auto clone_newns = CLONE_NEWNS;
inline constexpr auto clone_newpid = CLONE_NEWPID;
inline constexpr auto clone_newuser = CLONE_NEWUSER;
inline constexpr auto clone_newuts = CLONE_NEWUTS;
inline constexpr auto cpu_setsize = CPU_SETSIZE;
inline constexpr auto ficlone = FICLONE;
inline constexpr auto msg_nosignal = MSG_NOSIGNAL;
inline constexpr auto ms_nodev = MS_NODEV;
inline constexpr auto ms_nosuid = MS_NOSUID;
inline constexpr auto pr_set_pdeathsig = PR_SET_PDEATHSIG;
inline constexpr auto pt_interp = PT_INTERP;
inline constexpr auto sock_cloexec = SOCK_CLOEXEC;
inline constexpr auto sock_nonblock = SOCK_NONBLOCK;
inline constexpr auto statx_mnt_id = STATX_MNT_ID;

inline void cpu_zero(cpu_set_t& set) noexcept { CPU_ZERO(&set); }
inline void cpu_set(int cpu, cpu_set_t& set) noexcept { CPU_SET(cpu, &set); }
inline auto(major)(dev_t device) noexcept -> unsigned { return major(device); }
inline auto(minor)(dev_t device) noexcept -> unsigned { return minor(device); }
}
