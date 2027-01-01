// SPDX-License-Identifier: MIT
// Build a kbelf builtin library from the loaded app.so, so modules
// loaded with graceloader_module_load() can call into app.so.
//
// kbelf_reloc_perform ignores DT_NEEDED and resolves undefined symbols
// first against loaded instances, then against builtin libraries in the
// order they were added. graceloader_module_load adds
// kbelfx_builtin_libs (graceloader itself) first and this app builtin
// last, so a module's own symbols win, then graceloader, then app.so.
// The app instance stays loaded for the whole lifetime of the app
// (main.c only unloads kbelf_dyn after the entry point returns), so
// the addresses harvested here stay valid for every module load.
//
// This is built once, after kbelf_dyn_load, from the exec instance's
// dynsym/dynstr. Only defined, non-local symbols are exported; the
// symbol table and string table are read through kbelfx_*_from_user
// because they live in the loaded segments, not in the file.

#define KBELF_REVEAL_PRIVATE
#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "kbelf.h"
#include "app_builtin.h"

static const char TAG[] = "graceloader_app_builtin";

static kbelf_builtin_lib app_builtin_storage;
static kbelf_builtin_sym *app_builtin_syms = NULL;
static bool app_builtin_ready = false;

kbelf_builtin_lib const *graceloader_app_builtin(void) {
    return app_builtin_ready ? &app_builtin_storage : NULL;
}

bool graceloader_build_app_builtin(kbelf_dyn dyn) {
    if (!dyn || !dyn->exec_inst || !dyn->exec_file)
        return false;
    kbelf_inst inst = dyn->exec_inst;
    if (!inst->dynsym || !inst->dynstr || !inst->dynsym_len)
        return false;

    kbelf_builtin_sym *syms = NULL;
    size_t count = 0, cap = 0;

    for (kbelf_addr i = 1; i < inst->dynsym_len; i++) {
        kbelf_symentry sym = {0};
        if (!kbelfx_copy_from_user(inst, &sym, inst->dynsym + i * sizeof(kbelf_symentry), sizeof(kbelf_symentry)))
            break;
        if (sym.section == SHN_UNDEF)
            continue;
        if (KBELF_ST_BIND(sym.info) == STB_LOCAL)
            continue;
        ptrdiff_t len = kbelfx_strlen_from_user(inst, inst->dynstr + sym.name_index);
        if (len <= 0)
            continue;
        char *name = malloc((size_t)len + 1);
        if (!name)
            goto fail;
        if (!kbelfx_copy_from_user(inst, name, inst->dynstr + sym.name_index, (size_t)len + 1) || name[len]) {
            free(name);
            continue;
        }
        kbelf_addr value = (sym.section == SHN_ABS) ? sym.value : kbelf_inst_getvaddr(inst, sym.value);
        if (!value) {
            free(name);
            continue;
        }
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 64;
            kbelf_builtin_sym *next = realloc(syms, ncap * sizeof(*next));
            if (!next) {
                free(name);
                goto fail;
            }
            syms = next;
            cap = ncap;
        }
        syms[count].name = name;
        syms[count].vaddr = (size_t)value;
        count++;
    }
    if (!syms || !count)
        goto fail;
    app_builtin_syms = syms;
    app_builtin_storage.path = dyn->exec_file->path;
    app_builtin_storage.symbols_len = count;
    app_builtin_storage.symbols = app_builtin_syms;
    app_builtin_ready = true;
    ESP_LOGI(TAG, "Built app builtin from %s: %zu symbols", app_builtin_storage.path, count);
    return true;

fail:
    for (size_t i = 0; i < count; i++)
        free((char *)syms[i].name);
    free(syms);
    app_builtin_ready = false;
    ESP_LOGW(TAG, "Failed to build app builtin for %s", dyn->exec_file ? dyn->exec_file->path : "(null)");
    return false;
}
