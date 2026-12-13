#include "time_runtime.h"
#include "string_runtime.h"   // aiml_str_dup
#include <array>
#include <sys/time.h>
#include <unistd.h>
#include <ctime>
#include <iostream>

#ifdef __EMSCRIPTEN__
#  include <emscripten/emscripten.h>
#endif

extern "C" int64_t time_now_ms() {
    struct timeval tv;
    static_cast<void>(gettimeofday(&tv, nullptr));
    return static_cast<int64_t>(tv.tv_sec) * 1000 + static_cast<int64_t>(tv.tv_usec) / 1000;
}

extern "C" int64_t time_mono_ms() {
#ifdef __EMSCRIPTEN__
    return (int64_t)emscripten_get_now();
#else
    struct timespec ts;
    static_cast<void>(clock_gettime(CLOCK_MONOTONIC, &ts));
    return static_cast<int64_t>(ts.tv_sec) * 1000 + static_cast<int64_t>(ts.tv_nsec) / 1000000;
#endif
}

extern "C" char* time_format_utc(int64_t ms) {
    const time_t secs = static_cast<time_t>((ms / 1000));
    struct tm tmv{};
    std::array<char, 32> buf{};
    // "YYYY-MM-DD HH:MM" (UTC) — stabil in nativem + WASM-Build (gmtime_r/strftime).
    bool formatted = gmtime_r(&secs, &tmv) != nullptr;
    if (formatted) { formatted = strftime(buf.data(), buf.size(), "%Y-%m-%d %H:%M", &tmv) != 0; }
    if (!formatted) { buf[0] = '\0'; }
    return aiml_str_dup(buf.data());
}

extern "C" void time_sleep_ms(int32_t ms) {
#ifdef __EMSCRIPTEN__
    // Yields control to the JS event loop. Requires -sASYNCIFY at link time.
    emscripten_sleep((unsigned int)ms);
#else
    static_cast<void>(usleep(ms * 1000));
#endif
}
