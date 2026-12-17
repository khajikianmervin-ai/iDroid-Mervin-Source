// SPDX-License-Identifier: GPL-3.0-or-later
// Every way of asking says the same number of processors and amount of memory.
// With arguments, that they are these: specs CORES MEMORY_MIB (ikernel --cores, --memory).
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>
#include <unistd.h>

static int bad;
static void same(const char *what, uint64_t got, uint64_t want) {
    if (got != want) { printf("FAILED: %s %llu, want %llu\n", what, got, want); bad = 1; }
}
static uint64_t ask(const char *name) {
    uint64_t v = 0;
    size_t n = sizeof v;
    return sysctlbyname(name, &v, &n, NULL, 0) ? 0 : v;
}

int main(int argc, char **argv) {
    uint64_t cpus = ask("hw.ncpu"), mem = ask("hw.memsize");
    if (argc > 2) {
        same("hw.ncpu", cpus, (uint64_t)atoi(argv[1]));
        same("hw.memsize", mem >> 20, (uint64_t)atoi(argv[2]));
    }
    same("hw.activecpu", ask("hw.activecpu"), cpus);
    same("hw.logicalcpu", ask("hw.logicalcpu"), cpus);
    uint64_t levels = ask("hw.perflevel0.logicalcpu") + (ask("hw.nperflevels") > 1 ? ask("hw.perflevel1.logicalcpu") : 0);
    same("the performance levels together", levels, cpus);
    same("sysconf", (uint64_t)sysconf(_SC_NPROCESSORS_ONLN), cpus);
    host_basic_info_data_t h;
    mach_msg_type_number_t n = HOST_BASIC_INFO_COUNT;
    host_info(mach_host_self(), HOST_BASIC_INFO, (host_info_t)&h, &n);
    same("host_info processors", (uint64_t)h.avail_cpus, cpus);
    same("host_info memory", h.max_mem, mem);
    processor_info_array_t info;
    natural_t count;
    mach_msg_type_number_t words;
    if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &count, &info, &words) == KERN_SUCCESS)
        same("host_processor_info", count, cpus);
    fprintf(stderr, "%llu processors, %llu MiB\n", cpus, mem >> 20);
    if (!bad) printf("done\n");
    return bad;
}
