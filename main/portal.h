#pragma once
#include <stdbool.h>
// Setup web pages; on the setup AP (on_ap) also a catch-all DNS. Calling it
// again with on_ap = true adds the DNS to a server already running.
void portal_start(bool on_ap);
void portal_stop(void);
