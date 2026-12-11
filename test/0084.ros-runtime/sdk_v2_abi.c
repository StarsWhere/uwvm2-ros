#include <uwrosv2/capability.h>

void _start(uint32_t expected_result)
{
    if (uwrosv2_abi() != expected_result) __builtin_trap();
}
