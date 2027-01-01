// flock() for Windows (src/win/), on files only: a folder cannot be locked there.
#pragma once
#include "win/px.h"
enum { LOCK_SH = 1, LOCK_EX = 2, LOCK_NB = 4, LOCK_UN = 8 };
int flock(int fd, int how) PX(flock);
