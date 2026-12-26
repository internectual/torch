#pragma once
#include <process.h>
#include <cstdint>
#ifndef WIFEXITED
#define WIFEXITED(status) true
#define WEXITSTATUS(status) (status)
#endif
