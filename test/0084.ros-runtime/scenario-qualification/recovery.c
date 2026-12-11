/* The recovery workload runs on a monotonic timer and terminates within the scenario budget. */
typedef unsigned long long tick;
__attribute__((import_module("wasi_snapshot_preview1"), import_name("clock_time_get")))
extern unsigned clock_time_get(unsigned clock, tick precision, tick *out);

__attribute__((export_name("_start"))) void start(void) {
    tick initial, previous;
    if (clock_time_get(1, 1000000, &initial)) __builtin_trap();
    previous = initial;
    while (previous - initial < 300000000000ULL) {
        tick current;
        if (clock_time_get(1, 1000000, &current) || current < previous) __builtin_trap();
        previous = current;
    }
}
