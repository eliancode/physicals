// OpenSSL's headers ask for Winsock, for its struct timeval alone. Its other names would clash with POSIX's, which are
// in sys/socket.h beside this file; only the files of src/win/ that define PX_WINSOCK see the real one.
#pragma once
#ifdef PX_WINSOCK
#include_next <winsock2.h>
#else
#include <sys/time.h>
#endif
