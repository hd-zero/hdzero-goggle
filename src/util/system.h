#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

int system_exec(const char *command);
int system_script(const char *script);

// Does what this program prints go to a file under this folder (rc.sh does that with HDZGOGGLE.log)? An
// open file keeps a card from being unmounted: then from now on it goes nowhere.
bool system_output_leave(const char *folder);

// Append it to this file (again), if the file exists.
void system_output_to(const char *path);

#ifdef __cplusplus
}
#endif
