// SPDX-License-Identifier: MIT
// The ESP32-P4 LP core as seen from an app.
//
// Everything an app needs from the low power core is here: load a binary from
// the app's own directory, start it, hand it a pathfinding request, pick the
// answer up a few milliseconds later. The LP core is a separate physical core,
// so none of this blocks the caller -- submit() and poll() are two stores and a
// load, and the search happens on the other core in parallel with the game.
//
// The one thing that does block is graceloader_ulp_start(), which waits for the
// blob to write its ABI magic into the mailbox. That wait is what turns "the
// coprocessor silently never answers" into an esp_err_t.

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
// PRIu32/PRIx32/PRId64 in the bring-up logs below.
#include <inttypes.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"

#include "graceloader_ulp.h"

static const char* TAG = "ulp";

#if defined(CONFIG_ULP_COPROC_TYPE_LP_CORE)
#include "ulp_lp_core.h"
#include "ulp_lp_core_memory_shared.h"
#define HAVE_ULP 1
#else
#define HAVE_ULP 0
#endif

// How long graceloader_ulp_start() waits for the blob to announce itself, and
// how long an answered request is allowed to take before it is counted as a
// timeout. A full 8^3 search is a handful of milliseconds on a 17.5 MHz LP core
// (see pathfinding.md); both numbers are orders of magnitude above that on
// purpose, because a too-tight timeout looks exactly like a broken coprocessor.
#define ULP_BOOT_TIMEOUT_DEFAULT_MS 500
#define ULP_ANSWER_TIMEOUT_US 250000

typedef struct {
    bool loaded;
    bool running;

    uint32_t submits;
    uint32_t polls;
    uint32_t answers;
    uint32_t timeouts;
    uint32_t last_res_seq;

    // The request graceloader_ulp_path_submit() published, so poll() knows
    // which answer to wait for and abort() knows what to give up on. 0 is not
    // a valid sequence number (see next_seq), so 0 means "nothing outstanding".
    uint32_t outstanding_seq;
    int64_t submitted_us;
    bool timeout_counted;

    uint32_t next_seq;
} ulp_state_t;

static ulp_state_t s_ulp;

#if HAVE_ULP

// The mailbox address, derived the same way the ULP linker script derives it.
//
// IDF puts CONFIG_ULP_SHARED_MEM at the very end of the reserved LPRAM slice,
// and ulp_lp_core_memory_shared_cfg_get() returns its start from anywhere in the
// build. The ULP linker script carves GRACELOADER_ULP_MBOX_BYTES out immediately
// below that and lowers __stack_top to it, so "shared memory start minus the
// mailbox size" is the same address for both sides, for any reserve size, with
// nothing hardcoded.
static graceloader_ulp_mbox_t* mailbox(void)
{
    return (graceloader_ulp_mbox_t*)((uintptr_t)ulp_lp_core_memory_shared_cfg_get() -
                                     GRACELOADER_ULP_MBOX_BYTES);
}

esp_err_t graceloader_ulp_load_binary(const uint8_t* image, size_t len)
{
    if (image == NULL || len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (len > (size_t)CONFIG_ULP_COPROC_RESERVE_MEM) {
        ESP_LOGE(TAG, "ULP binary is %u bytes, only %d bytes of LPRAM are reserved for it",
                 (unsigned)len, CONFIG_ULP_COPROC_RESERVE_MEM);
        ESP_LOGE(TAG, "if this binary was built by an app, it was built against a different "
                      "CONFIG_ULP_COPROC_RESERVE_MEM than this graceloader has");
        return ESP_ERR_INVALID_SIZE;
    }

    const graceloader_ulp_mbox_t* mbox = mailbox();
    ESP_LOGI(TAG, "loading %u bytes into the %d byte LPRAM reserve (mailbox at %p, "
                  "shared mem at %p, reserve base %p)",
             (unsigned)len, CONFIG_ULP_COPROC_RESERVE_MEM, mbox,
             ulp_lp_core_memory_shared_cfg_get(),
             (void*)((uintptr_t)ulp_lp_core_memory_shared_cfg_get() -
                     CONFIG_ULP_COPROC_RESERVE_MEM + CONFIG_ULP_SHARED_MEM));

    // ulp_lp_core_load_binary() stops the LP core first, then memsets the whole
    // reserve and copies the image in. The memset is what zeroes the blob's .bss,
    // which is why the blob does not have to worry about stale state from a
    // previous load.
    esp_err_t err = ulp_lp_core_load_binary(image, len);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ulp_lp_core_load_binary() failed: %s", esp_err_to_name(err));
        return err;
    }

    s_ulp.loaded = true;
    s_ulp.running = false;
    s_ulp.outstanding_seq = 0;
    return ESP_OK;
}

esp_err_t graceloader_ulp_load_file(const char* path)
{
    if (path == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    FILE* f = fopen(path, "rb");
    if (f == NULL) {
        ESP_LOGE(TAG, "cannot open ULP binary '%s'", path);
        return ESP_ERR_NOT_FOUND;
    }

    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return ESP_FAIL;
    }
    long size = ftell(f);
    rewind(f);
    if (size <= 0) {
        ESP_LOGE(TAG, "ULP binary '%s' is empty", path);
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }
    if (size > CONFIG_ULP_COPROC_RESERVE_MEM) {
        ESP_LOGE(TAG, "ULP binary '%s' is %ld bytes, reserve is %d", path, size,
                 CONFIG_ULP_COPROC_RESERVE_MEM);
        fclose(f);
        return ESP_ERR_INVALID_SIZE;
    }

    // PSRAM on purpose. The LP core can never reach PSRAM, but it does not have
    // to: ulp_lp_core_load_binary() copies the buffer into LPRAM on the HP side.
    // A 16 KiB staging buffer out of internal SRAM would be the scarce thing
    // this feature is trying not to spend.
    uint8_t* image = heap_caps_malloc((size_t)size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (image == NULL) {
        image = malloc((size_t)size);
    }
    if (image == NULL) {
        ESP_LOGE(TAG, "no memory for a %ld byte ULP binary", size);
        fclose(f);
        return ESP_ERR_NO_MEM;
    }

    size_t got = fread(image, 1, (size_t)size, f);
    fclose(f);
    if (got != (size_t)size) {
        ESP_LOGE(TAG, "short read on '%s': %zu of %ld bytes", path, got, size);
        free(image);
        return ESP_FAIL;
    }

    esp_err_t err = graceloader_ulp_load_binary(image, (size_t)size);
    free(image);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "loaded ULP binary '%s' (%ld bytes)", path, size);
    }
    return err;
}

esp_err_t graceloader_ulp_start(uint32_t timeout_ms)
{
    if (!s_ulp.loaded) {
        ESP_LOGE(TAG, "graceloader_ulp_start() before loading a binary");
        return ESP_ERR_INVALID_STATE;
    }
    if (s_ulp.running) {
        return ESP_OK;
    }

    if (timeout_ms == 0) {
        timeout_ms = ULP_BOOT_TIMEOUT_DEFAULT_MS;
    }

    graceloader_ulp_mbox_t* mbox = mailbox();
    mbox->ctl.magic = 0;

    ulp_lp_core_cfg_t cfg = {
        // The HP core wakes the LP core by hand, one request at a time. No LP
        // timer: the coprocessor is idle between requests rather than polling a
        // schedule, and an idle LP core costs nothing.
        .wakeup_source = ULP_LP_CORE_WAKEUP_SOURCE_HP_CPU,
        // Boot straight into the blob's reset vector instead of the LP ROM. The
        // LP ROM exists to bring the LP peripherals up for a deep-sleep wake,
        // and this coprocessor is never asleep while the game is running.
        .skip_lp_rom_boot = true,
    };

    esp_err_t err = ulp_lp_core_run(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ulp_lp_core_run() failed: %s", esp_err_to_name(err));
        return err;
    }
    s_ulp.running = true;

    // Wait for main() to have run. Polling the mailbox rather than delaying a
    // fixed amount says something useful when it fails: the blob is loaded but
    // never got as far as writing its magic.
    const int64_t deadline = esp_timer_get_time() + (int64_t)timeout_ms * 1000;
    while (mbox->ctl.magic != GRACELOADER_ULP_ABI_MAGIC) {
        if (esp_timer_get_time() > deadline) {
            ESP_LOGE(TAG, "ULP binary did not report its ABI magic within %" PRIu32 " ms "
                          "(mailbox magic is 0x%08" PRIx32 ", expected 0x%08" PRIx32 ")",
                     timeout_ms, mbox->ctl.magic, (uint32_t)GRACELOADER_ULP_ABI_MAGIC);
            ESP_LOGE(TAG, "wrong binary, or built against a different reserve size, "
                          "or trapped before main()");
            ulp_lp_core_stop();
            s_ulp.running = false;
            return ESP_ERR_NOT_FOUND;
        }
        vTaskDelay(pdMS_TO_TICKS(5));
    }

    if (mbox->ctl.version != GRACELOADER_ULP_ABI_VERSION) {
        ESP_LOGE(TAG, "ULP binary ABI version is %" PRIu32 ", graceloader expects %" PRIu32,
                 mbox->ctl.version, GRACELOADER_ULP_ABI_VERSION);
        ulp_lp_core_stop();
        s_ulp.running = false;
        return ESP_ERR_INVALID_VERSION;
    }

    s_ulp.outstanding_seq = 0;
    s_ulp.timeout_counted = false;
    ESP_LOGI(TAG, "ULP core running: ABI v%" PRIu32 ", mailbox at %p, reserve %d bytes",
             mbox->ctl.version, mbox, CONFIG_ULP_COPROC_RESERVE_MEM);
    return ESP_OK;
}

esp_err_t graceloader_ulp_stop(void)
{
    if (!s_ulp.running) {
        return ESP_OK;
    }
    ulp_lp_core_stop();
    s_ulp.running = false;
    s_ulp.outstanding_seq = 0;
    ESP_LOGI(TAG, "ULP core stopped (blob stays resident, %d bytes in LPRAM)",
             CONFIG_ULP_COPROC_RESERVE_MEM);
    return ESP_OK;
}

bool graceloader_ulp_is_running(void)
{
    return s_ulp.running;
}

bool graceloader_ulp_is_loaded(void)
{
    return s_ulp.loaded;
}

size_t graceloader_ulp_reserve_bytes(void)
{
    return (size_t)CONFIG_ULP_COPROC_RESERVE_MEM;
}

graceloader_ulp_mbox_t* graceloader_ulp_mailbox(void)
{
    return mailbox();
}

graceloader_ulp_path_req_t* graceloader_ulp_path_request(void)
{
    return &mailbox()->req;
}

esp_err_t graceloader_ulp_path_submit(void)
{
    if (!s_ulp.loaded || !s_ulp.running) {
        return ESP_ERR_INVALID_STATE;
    }

    graceloader_ulp_mbox_t* mbox = mailbox();

    // One request in flight at a time. Overwriting a request the LP core is
    // reading would let it search half-old, half-new data, which is the kind of
    // bug that shows up as a mob walking into a wall once every few minutes.
    if (s_ulp.outstanding_seq != 0 && mbox->res.res_seq != s_ulp.outstanding_seq) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_ulp.next_seq == 0) {
        s_ulp.next_seq = 1;
    }
    s_ulp.outstanding_seq = s_ulp.next_seq++;
    // The request's map, goal and cost tables were filled in by the caller
    // through graceloader_ulp_path_request(), and req_seq is what publishes
    // them. This fence is the difference between that being an ordering the
    // compiler happens to keep and an ordering it promises: without it, a
    // reordering that moves req_seq above the map writes a request the LP
    // core can read half-filled, which is a mob walking into a wall once
    // every few minutes and impossible to reproduce.
    //
    // A compiler fence is enough here, not a memory-ordering one: LPRAM is
    // outside every cacheable range on the P4 (sdkconfigs/tanmatsu), so the
    // stores are already in the same memory the LP core reads, in order.
    __atomic_signal_fence(__ATOMIC_SEQ_CST);
    mbox->req.req_seq = s_ulp.outstanding_seq;
    s_ulp.submitted_us = esp_timer_get_time();
    s_ulp.timeout_counted = false;
    s_ulp.submits++;

    // Wakes the LP core out of its wfi and gives it a PMU interrupt; its
    // handler clears it and its main loop then sees the new req_seq.
    ulp_lp_core_sw_intr_to_lp_trigger();
    return ESP_OK;
}

bool graceloader_ulp_path_poll(graceloader_ulp_path_res_t* out)
{
    s_ulp.polls++;

    if (!s_ulp.loaded || !s_ulp.running || s_ulp.outstanding_seq == 0) {
        return false;
    }

    const graceloader_ulp_mbox_t* mbox = mailbox();
    if (mbox->res.res_seq != s_ulp.outstanding_seq) {
        if (!s_ulp.timeout_counted &&
            (esp_timer_get_time() - s_ulp.submitted_us) > ULP_ANSWER_TIMEOUT_US) {
            s_ulp.timeout_counted = true;
            s_ulp.timeouts++;
            ESP_LOGW(TAG, "ULP has not answered request %" PRIu32 " in %" PRId64 " us "
                          "(res_seq is %" PRIu32 ", busy=%" PRIu32 ")",
                     s_ulp.outstanding_seq,
                     esp_timer_get_time() - s_ulp.submitted_us,
                     mbox->res.res_seq, mbox->ctl.busy);
        }
        return false;
    }

    s_ulp.last_res_seq = mbox->res.res_seq;
    s_ulp.outstanding_seq = 0;
    s_ulp.answers++;
    if (out != NULL) {
        *out = mbox->res;
    }
    return true;
}

void graceloader_ulp_path_abort(void)
{
    if (s_ulp.outstanding_seq != 0) {
        ESP_LOGD(TAG, "dropping outstanding ULP request %" PRIu32, s_ulp.outstanding_seq);
        s_ulp.outstanding_seq = 0;
    }
}

void graceloader_ulp_get_stats(graceloader_ulp_stats_t* out)
{
    if (out == NULL) {
        return;
    }
    memset(out, 0, sizeof(*out));
    out->loaded = s_ulp.loaded;
    out->running = s_ulp.running;
    out->reserve_bytes = (uint32_t)CONFIG_ULP_COPROC_RESERVE_MEM;
    out->submits = s_ulp.submits;
    out->polls = s_ulp.polls;
    out->answers = s_ulp.answers;
    out->timeouts = s_ulp.timeouts;
    out->last_res_seq = s_ulp.last_res_seq;
    out->ctl = mailbox()->ctl;
}

#else  // !HAVE_ULP

// A graceloader built without the LP core still exports the whole API, so an
// app links, calls these, and gets ESP_ERR_NOT_SUPPORTED instead of failing to
// load with "Missing symbol: graceloader_ulp_start". The app can then log that
// the coprocessor is not there and carry on without it.

esp_err_t graceloader_ulp_load_binary(const uint8_t* image, size_t len)
{
    (void)image;
    (void)len;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t graceloader_ulp_load_file(const char* path)
{
    (void)path;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t graceloader_ulp_start(uint32_t timeout_ms)
{
    (void)timeout_ms;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t graceloader_ulp_stop(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

bool graceloader_ulp_is_running(void)
{
    return false;
}

bool graceloader_ulp_is_loaded(void)
{
    return false;
}

size_t graceloader_ulp_reserve_bytes(void)
{
    return 0;
}

graceloader_ulp_mbox_t* graceloader_ulp_mailbox(void)
{
    return NULL;
}

graceloader_ulp_path_req_t* graceloader_ulp_path_request(void)
{
    return NULL;
}

esp_err_t graceloader_ulp_path_submit(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

bool graceloader_ulp_path_poll(graceloader_ulp_path_res_t* out)
{
    (void)out;
    return false;
}

void graceloader_ulp_path_abort(void)
{
}

void graceloader_ulp_get_stats(graceloader_ulp_stats_t* out)
{
    if (out != NULL) {
        memset(out, 0, sizeof(*out));
    }
}

#endif  // HAVE_ULP
