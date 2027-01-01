// SPDX-License-Identifier: MIT
// Dynamic modules for apps, see graceloader.h.
//
// A module is another ELF shared object, built exactly like app.so
// (-shared -nostdlib -fPIC, app.ld, linked only against fakelib
// liball.so). This loads it with kbelf's file/instance/relocation
// API directly, rather than kbelf_dyn: kbelf_dyn_load counts
// init/fini functions only for DT_NEEDED libraries, so a module's
// own .init_array/.fini_array (itself the "executable") would
// never run. The low-level API runs them, and handles a single
// file whose only DT_NEEDED is the builtin liball.so, which
// kbelf_reloc resolves against kbelfx_builtin_libs (graceloader's
// exported symbols), then against the app.so builtin built by
// app_builtin.c after kbelf_dyn_load (so a module can call into
// app.so). A module still cannot call into another module: its
// undefined symbols resolve only against its own code, graceloader
// and app.so.

#include <stdlib.h>
#include "esp_log.h"
#include "kbelf.h"
#include "graceloader.h"
#include "app_builtin.h"

static const char TAG[] = "graceloader_module";

struct graceloader_module {
    kbelf_file file;
    kbelf_inst  inst;
    bool        unloading;
};

static void cache_sync_all(kbelf_inst inst) {
    for (size_t i = 0; i < kbelf_inst_segment_len(inst); i++) {
        kbelf_segment seg = kbelf_inst_segment_get(inst, i);
        kbelfx_cache_sync(seg.laddr, seg.size);
    }
}

static void run_forward(kbelf_inst inst, size_t (*len_fn)(kbelf_inst), kbelf_addr (*get_fn)(kbelf_inst, size_t)) {
    size_t len = len_fn(inst);
    for (size_t i = 0; i < len; i++) {
        kbelf_addr addr = get_fn(inst, i);
        if (addr)
            ((void (*)(void))addr)();
    }
}

// Fini in the reverse order of init: kbelf_inst_fini_get returns
// fini_func first, then .fini_array in order, so walking it
// backwards runs .fini_array reversed, then fini_func last.
static void run_fini_reverse(kbelf_inst inst) {
    size_t len = kbelf_inst_fini_len(inst);
    for (size_t i = len; i > 0; i--) {
        kbelf_addr addr = kbelf_inst_fini_get(inst, i - 1);
        if (addr)
            ((void (*)(void))addr)();
    }
}

bool graceloader_module_load(const char* path, graceloader_module_t** module) {
    if (!path || !module)
        return false;
    *module = NULL;

    struct graceloader_module* handle = malloc(sizeof(*handle));
    if (!handle) {
        ESP_LOGE(TAG, "Out of memory loading %s", path);
        return false;
    }
    handle->file      = NULL;
    handle->inst      = NULL;
    handle->unloading = false;

    kbelf_reloc reloc = NULL;

    handle->file = kbelf_file_open(path, NULL);
    if (!handle->file) {
        ESP_LOGE(TAG, "Failed to open module %s", path);
        goto fail;
    }

    handle->inst = kbelf_inst_load(handle->file, 0);
    if (!handle->inst) {
        ESP_LOGE(TAG, "Failed to load module %s", path);
        goto fail;
    }

    // Cache coherence before relocation, exactly as main.c does for
    // app.so: relocation reads the dynamic/hash/symbol tables
    // straight out of the freshly loaded segments.
    cache_sync_all(handle->inst);

    reloc = kbelf_reloc_create();
    if (!reloc) {
        ESP_LOGE(TAG, "Failed to create relocation context for %s", path);
        goto fail;
    }
    for (size_t i = 0; i < kbelfx_builtin_libs_len; i++) {
        if (!kbelf_reloc_add_builtin(reloc, kbelfx_builtin_libs[i])) {
            ESP_LOGE(TAG, "Failed to add builtin library for %s", path);
            goto fail;
        }
    }
    // Last: app.so builtin, so own symbols > graceloader > app.so.
    kbelf_builtin_lib const *app_lib = graceloader_app_builtin();
    if (app_lib && !kbelf_reloc_add_builtin(reloc, app_lib)) {
        ESP_LOGE(TAG, "Failed to add app builtin library for %s", path);
        goto fail;
    }
    if (!kbelf_reloc_add(reloc, handle->file, handle->inst)) {
        ESP_LOGE(TAG, "Failed to add module %s to relocation", path);
        goto fail;
    }
    if (!kbelf_reloc_perform(reloc)) {
        ESP_LOGE(TAG, "Relocation failed for %s", path);
        goto fail;
    }
    kbelf_reloc_destroy(reloc);
    reloc = NULL;
    cache_sync_all(handle->inst);

    run_forward(handle->inst, kbelf_inst_preinit_len, kbelf_inst_preinit_get);
    run_forward(handle->inst, kbelf_inst_init_len, kbelf_inst_init_get);

    ESP_LOGI(TAG, "Loaded module %s", path);
    *module = handle;
    return true;

fail:
    if (reloc)
        kbelf_reloc_destroy(reloc);
    if (handle->inst)
        kbelf_inst_unload(handle->inst);
    if (handle->file)
        kbelf_file_close(handle->file);
    free(handle);
    return false;
}

void* graceloader_module_entrypoint(graceloader_module_t* module) {
    if (!module || module->unloading || !module->inst)
        return NULL;
    return (void*)kbelf_inst_entrypoint(module->inst);
}

void graceloader_module_unload(graceloader_module_t* module) {
    if (!module || module->unloading || !module->inst)
        return;
    // Guard against a reentrant unload from a fini function.
    module->unloading = true;
    run_fini_reverse(module->inst);
    kbelf_inst_unload(module->inst);
    if (module->file)
        kbelf_file_close(module->file);
    free(module);
}
