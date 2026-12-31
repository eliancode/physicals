// The C runtime's <errno.h> with the two names of POSIX it lacks.
#pragma once
#include_next <errno.h>
#ifndef EHOSTDOWN
#define EHOSTDOWN 1064 // as Winsock's WSAEHOSTDOWN, minus its offset of 9000
#endif
