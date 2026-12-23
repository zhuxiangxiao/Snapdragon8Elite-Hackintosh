#pragma once
#if defined(__has_include_next) && __has_include_next(<sys/errno.h>)
#include_next <sys/errno.h>
#else
#include <cerrno>
#endif
