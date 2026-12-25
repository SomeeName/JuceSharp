#pragma once

#if defined(_WIN32)
 #ifndef NOMINMAX
  #define NOMINMAX
 #endif
 #ifndef WIN32_LEAN_AND_MEAN
  #define WIN32_LEAN_AND_MEAN
 #endif
 #include <windows.h>
 #include <objbase.h>
#endif

namespace dotcharter
{

/// COM for the calling thread while this lives. A thread that has COM already
/// keeps it as it is.
class ComScope
{
public:
#if defined(_WIN32)
    ComScope() noexcept : started_(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}
    ~ComScope() { if (started_) CoUninitialize(); }
#else
    ComScope() noexcept {}
#endif
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;

#if defined(_WIN32)
private:
    const bool started_;
#endif
};

} // namespace dotcharter
