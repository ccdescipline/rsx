#pragma once
#include <cstdarg>
#include <stdio.h>

#if defined(RSX_LIB)
// rsxlib.dll: log lines go to the callback passed to rsx_init (rsxlib/rsxlib.cpp), not to stdout.
void RsxLib_LogV(const char* fmt, va_list args);

inline void Log(const char* fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	RsxLib_LogV(fmt, args);
	va_end(args);
}
#elif defined(_DEBUG) || defined(BUILD_NOGUI)
inline void Log(const char* fmt, ...)
{
	va_list args;
	va_start(args, fmt);
	vprintf(fmt, args);
	va_end(args);
}
#else
#define Log(...) ((void)nullptr)
#endif