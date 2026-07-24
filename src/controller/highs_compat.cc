// Compatibility shim: provide glibc-2.38+ symbols needed by the pre-built
// libhighs.a on systems with glibc < 2.38.
#include <cstdlib>
#include <cstdarg>
#include <cstdio>

extern "C" {

long int __isoc23_strtol(const char* s, char** endptr, int base) {
    return strtol(s, endptr, base);
}

unsigned long int __isoc23_strtoul(const char* s, char** endptr, int base) {
    return strtoul(s, endptr, base);
}

long long int __isoc23_strtoll(const char* s, char** endptr, int base) {
    return strtoll(s, endptr, base);
}

int __isoc23_sscanf(const char* s, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int r = vsscanf(s, fmt, args);
    va_end(args);
    return r;
}

} // extern "C"
