// The operating-system headers behind process, path and file-replacement code.
#pragma once

#ifdef _WIN32
#include <io.h>
#include <process.h>
#include <direct.h>
#include <fcntl.h>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// DuckDB's FileSystem::CreateDirectory is not the Win32 API macro.
#ifdef CreateDirectory
#undef CreateDirectory
#endif
#define popen  _popen
#define pclose _pclose
#else
#include <unistd.h>
#include <sys/wait.h>
#include <poll.h>
#include <signal.h>
#include <ftw.h>
#endif
