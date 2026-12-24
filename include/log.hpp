#pragma once

void log_line(const char* level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

#ifndef NDEBUG
#define LOG_DEBUG(...) log_line("D", __VA_ARGS__)
#else
#define LOG_DEBUG(...) ((void)0)
#endif

#define LOG_INFO(...) log_line("I", __VA_ARGS__)
#define LOG_WARN(...) log_line("W", __VA_ARGS__)
#define LOG_ERROR(...) log_line("E", __VA_ARGS__)
