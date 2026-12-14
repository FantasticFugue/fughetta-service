module affinity;
import sys;
import async;

namespace affinity {
void bind_current(cores::core_index core) noexcept {
    cpu_set_t set;
    sys::cpu_zero(set);
    sys::cpu_set(core.value % sys::cpu_setsize, set);
    ::pthread_setaffinity_np(::pthread_self(), sizeof set, &set);
}
}
