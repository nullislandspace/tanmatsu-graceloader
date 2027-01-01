// SPDX-License-Identifier: MIT
// Build a kbelf builtin library from the loaded app.so, so modules
// loaded with graceloader_module_load() can call into app.so.
// See app_builtin.c.
#ifndef APP_BUILTIN_H
#define APP_BUILTIN_H

#include <stdbool.h>
#include "kbelf.h"

bool graceloader_build_app_builtin(kbelf_dyn dyn);
kbelf_builtin_lib const *graceloader_app_builtin(void);

#endif
