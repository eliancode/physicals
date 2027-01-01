// How Linux asks the person: notify-send, which every desktop's notification service answers.
#include "server.h"

Desktop desktop_system(void) { return desktop_notify_send(S("notify-send")); }
