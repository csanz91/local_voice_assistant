// microWakeWord inference engine for Sebastian.
//
// Model: any microWakeWord v2 streaming model (stream_state_internal_quant).
// Input: [1, N, 40] int8 — N consecutive 10ms filterbank feature frames, where
//        N is the training stride (stock okay_nabu: 3; the Apple Silicon
//        trainer's models: 2). N is read from the model at init.
// Output: [1, 1] uint8 — detection probability.
//
// The audio frontend converts 16kHz PCM to 40-channel log-mel filterbank
// features with a 30ms window and 10ms step. We accumulate N feature frames
// before each model Invoke(). The streaming CNN's internal state lives in the
// tensor arena and is preserved between Invoke() calls automatically.
//
// Quantization:
//   Frontend output: uint16; divide by 25.6f → float in [0, ~26] (pymicro-features convention)
//   Input/output quantization parameters are read from the model's tensors at init
//   (okay_nabu: input scale=0.10196079, zp=-128; output scale=1/256, zp=0).

#include "mww.h"
#include <cmath>
#include <cstring>
#include <new>

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/micro/micro_resource_variable.h"
#include "tensorflow/lite/schema/schema_generated.h"

// Microfrontend — bundled in components/mww/microfrontend/
#include "microfrontend/frontend_util.h"
#include "microfrontend/frontend.h"

// ── Constants ────────────────────────────────────────────────────────────────

static constexpr int   kNumChannels = 40;
static constexpr int   kSampleRate  = 16000;
static constexpr int   kWindowMs    = 30;
static constexpr int   kStepMs      = 10;

// Default quantization (okay_nabu); overridden from model tensors in mww_init().
static constexpr float kDefaultInScale  = 0.10196079f;
static constexpr int   kDefaultInZp     = -128;
static constexpr float kDefaultOutScale = 0.00390625f;
static constexpr int   kDefaultOutZp    = 0;

// ESPHome microWakeWord v2 models use up to 20 VAR_HANDLE resource variables
// (okay_nabu uses 6; each slot is 20 bytes in the PSRAM arena).
static constexpr int kMaxResourceVariables = 20;

// Tensor arena, allocated in PSRAM; its size is passed to mww_init() by the
// caller (wakeword.zig, per model). The model JSON's tensor_arena_size
// undercounts: resource variables (streaming state) also live here. okay_nabu
// truly needs ~36.5KB (measured via arena_used_bytes()), so it gets 40KB.
// AllocateTensors() failure halts the device, so do not trim below the margin
// without re-measuring (the "used=… of …" boot log reports the live figure).
//
// PSRAM, not internal SRAM: as a static internal array these 40KB were the
// single largest internal consumer, and with the USB stack now resident
// (convivencia) the LiveKit session ran out of internal/DMA heap mid-connect
// ("Not enough memory for agent"). okay_nabu's working set (~34KB) fits the
// S3's 64KB data cache, so inference stays inside its budget — a larger model
// may not: the 5s telemetry's feed_max is the number to watch.
static size_t arena_bytes = 0;

// ── Static state ─────────────────────────────────────────────────────────────

static uint8_t        *tensor_arena = nullptr;
static FrontendState   frontend_state;
alignas(tflite::MicroInterpreter) static uint8_t interp_storage[sizeof(tflite::MicroInterpreter)];
static tflite::MicroInterpreter *interpreter = nullptr;
static tflite::MicroResourceVariables *resource_vars = nullptr;

static float in_scale  = kDefaultInScale;
static int   in_zp     = kDefaultInZp;
static float out_scale = kDefaultOutScale;
static int   out_zp    = kDefaultOutZp;

// Feature ring: frames_per_invoke slots, read from the model input [1, N, 40].
static constexpr int kMaxFramesPerInvoke = 4;
static int    frames_per_invoke = 3;
static int8_t feat_ring[kMaxFramesPerInvoke][kNumChannels];
static int    feat_count = 0;

// Sliding window
static float  prob_win[16];
static int    prob_idx    = 0;
static int    prob_filled = 0;
static int    win_size    = 4;
static float  cutoff      = 0.62f;
static float  last_prob_g = 0; // survives mww_reset for diagnostics

// ── Resolver with exactly the ops our model uses ─────────────────────────────
// Ops: CALL_ONCE, VAR_HANDLE, ASSIGN_VARIABLE, READ_VARIABLE,
//      RESHAPE, CONCATENATION, STRIDED_SLICE, CONV_2D, DEPTHWISE_CONV_2D,
//      SPLIT_V, FULLY_CONNECTED, LOGISTIC, QUANTIZE
using OpResolver = tflite::MicroMutableOpResolver<13>;
static OpResolver resolver;
static bool ops_registered = false;

static void RegisterOpsOnce() {
    if (ops_registered) return;
    resolver.AddCallOnce();
    resolver.AddVarHandle();
    resolver.AddAssignVariable();
    resolver.AddReadVariable();
    resolver.AddReshape();
    resolver.AddConcatenation();
    resolver.AddStridedSlice();
    resolver.AddConv2D();
    resolver.AddDepthwiseConv2D();
    resolver.AddSplitV();
    resolver.AddFullyConnected();
    resolver.AddLogistic();
    resolver.AddQuantize();
    ops_registered = true;
}

// ── Helpers ──────────────────────────────────────────────────────────────────

static inline int8_t quantize(uint16_t raw) {
    // pymicro-features (used in training) exposes the microfrontend's uint16
    // output divided by 25.6 — NOT by 256. Verified numerically against the
    // host: raw=639 → 24.96 (pymicro) vs 2.49 (raw/256, 10x too small).
    float f = raw / 25.6f;
    int   q = (int)roundf(f / in_scale) + in_zp;
    return (int8_t)(q < -128 ? -128 : (q > 127 ? 127 : q));
}

static void freeArena() {
    if (tensor_arena != nullptr) {
        heap_caps_free(tensor_arena);
        tensor_arena = nullptr;
    }
    arena_bytes = 0;
}

// ── Public API ───────────────────────────────────────────────────────────────

bool mww_init(const uint8_t *model_data, size_t /*model_len*/,
              float probability_cutoff, int window_size, size_t arena_size) {
    if (model_data == nullptr || arena_size == 0) {
        ESP_LOGE("mww", "invalid init arguments (model=%p arena=%u)",
                 model_data, (unsigned)arena_size);
        return false;
    }

    if (interpreter != nullptr) {
        interpreter->~MicroInterpreter();
        interpreter = nullptr;
        resource_vars = nullptr;
    }
    freeArena();

    cutoff   = probability_cutoff;
    win_size = window_size < 1 ? 1 : (window_size > 16 ? 16 : window_size);

    // Audio frontend — parameters match the training configuration.
    struct FrontendConfig cfg = {};
    FrontendFillConfigWithDefaults(&cfg);
    cfg.window.size_ms               = kWindowMs; // override default (25)
    cfg.window.step_size_ms          = kStepMs;
    cfg.filterbank.num_channels      = kNumChannels;
    cfg.filterbank.lower_band_limit  = 125.0f;
    cfg.filterbank.upper_band_limit  = 7500.0f;
    cfg.pcan_gain_control.enable_pcan = 1; // matches training: enable_pcan=True
    if (!FrontendPopulateState(&cfg, &frontend_state, kSampleRate)) {
        ESP_LOGE("mww", "FrontendPopulateState failed");
        return false;
    }

    // TFLite Micro. The streaming CNN keeps its temporal state in resource
    // variables (VAR_HANDLE ops), which require an explicit MicroResourceVariables.
    RegisterOpsOnce();
    auto *model = tflite::GetModel(model_data);
    if (model->version() != TFLITE_SCHEMA_VERSION) {
        ESP_LOGE("mww", "model schema v%u, runtime expects v%u",
                 (unsigned)model->version(), (unsigned)TFLITE_SCHEMA_VERSION);
        return false;
    }

    arena_bytes = arena_size;
    tensor_arena = (uint8_t *)heap_caps_aligned_alloc(
        16, arena_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (tensor_arena == nullptr) {
        ESP_LOGE("mww", "tensor arena: %u bytes of PSRAM unavailable", (unsigned)arena_bytes);
        arena_bytes = 0;
        return false;
    }

    tflite::MicroAllocator *allocator =
        tflite::MicroAllocator::Create(tensor_arena, arena_bytes);
    if (allocator == nullptr) {
        ESP_LOGE("mww", "MicroAllocator::Create failed (arena %u bytes)", (unsigned)arena_bytes);
        freeArena();
        return false;
    }

    tflite::MicroResourceVariables *variables =
        tflite::MicroResourceVariables::Create(allocator, kMaxResourceVariables);
    if (variables == nullptr) {
        ESP_LOGE("mww", "MicroResourceVariables::Create failed (arena %u bytes)", (unsigned)arena_bytes);
        freeArena();
        return false;
    }

    auto *candidate = new (interp_storage) tflite::MicroInterpreter(
        model, resolver, allocator, variables);

    // A model that needs an op missing from RegisterOpsOnce() or more arena than
    // arena_bytes fails here; TFLM logs which one just above this line.
    if (candidate->AllocateTensors() != kTfLiteOk) {
        ESP_LOGE("mww", "AllocateTensors failed (arena %u bytes)", (unsigned)arena_bytes);
        candidate->~MicroInterpreter();
        freeArena();
        return false;
    }

    // Measure actual arena occupancy so the caller's arena size can be
    // right-sized: this reports what the model + streaming resource variables
    // truly need.
    ESP_LOGI("mww", "tensor arena: used=%u of %u bytes (slack=%d)",
             (unsigned)candidate->arena_used_bytes(), (unsigned)arena_bytes,
             (int)arena_bytes - (int)candidate->arena_used_bytes());

    TfLiteTensor *in = candidate->input(0);
    if (in == nullptr || in->dims == nullptr || in->dims->size != 3 ||
        in->dims->data[0] != 1 ||
        in->dims->data[1] < 1 || in->dims->data[1] > kMaxFramesPerInvoke ||
        in->dims->data[2] != kNumChannels ||
        in->type != kTfLiteInt8) {
        ESP_LOGE("mww", "unsupported model input (want int8 [1, 1..%d, %d])",
                 kMaxFramesPerInvoke, kNumChannels);
        candidate->~MicroInterpreter();
        freeArena();
        return false;
    }

    TfLiteTensor *out = candidate->output(0);
    if (out == nullptr || out->type != kTfLiteUInt8 || out->bytes < 1) {
        ESP_LOGE("mww", "unsupported model output (want uint8 >= 1 byte)");
        candidate->~MicroInterpreter();
        freeArena();
        return false;
    }

    in_scale  = in->params.scale  > 0.0f ? in->params.scale  : kDefaultInScale;
    in_zp     = in->params.scale  > 0.0f ? in->params.zero_point : kDefaultInZp;
    out_scale = out->params.scale > 0.0f ? out->params.scale : kDefaultOutScale;
    out_zp    = out->params.scale > 0.0f ? out->params.zero_point : kDefaultOutZp;

    frames_per_invoke = in->dims->data[1];
    interpreter = candidate;
    resource_vars = variables;
    mww_reset();

    ESP_LOGI("mww", "model input [1, %d, %d]: one inference per %d ms",
             frames_per_invoke, kNumChannels, frames_per_invoke * kStepMs);

    return true;
}

bool mww_feed(const int16_t *pcm_16k, int num_samples) {
    if (!interpreter || pcm_16k == nullptr || num_samples <= 0) return false;

    size_t consumed = 0;
    while (consumed < (size_t)num_samples) {
        size_t num_read = 0;
        struct FrontendOutput out = FrontendProcessSamples(
            &frontend_state,
            pcm_16k + consumed,
            (size_t)num_samples - consumed,
            &num_read);
        consumed += num_read;
        if (out.size == 0) continue;

        // Quantize feature frame into the next slot.
        for (int i = 0; i < kNumChannels; i++) {
            feat_ring[feat_count][i] = quantize(i < (int)out.size ? out.values[i] : 0);
        }
        feat_count++;

        // Streaming contract: the model consumes frames_per_invoke FRESH frames
        // per Invoke (okay_nabu: [1,3,40], stride 30ms). Invoking on overlapping
        // windows would advance the internal state on duplicated data.
        if (feat_count < frames_per_invoke) continue;
        feat_count = 0;

        int8_t *inp = interpreter->input(0)->data.int8;
        for (int f = 0; f < frames_per_invoke; f++) {
            memcpy(inp + f * kNumChannels, feat_ring[f], kNumChannels);
        }

        if (interpreter->Invoke() != kTfLiteOk) continue;

        float prob = ((float)interpreter->output(0)->data.uint8[0] - (float)out_zp) * out_scale;
        last_prob_g = prob;

        prob_win[prob_idx] = prob;
        prob_idx = (prob_idx + 1) % win_size;
        if (prob_filled < win_size) prob_filled++;

        // Detection = moving average of the last win_size probabilities
        // above the cutoff (microWakeWord/ESPHome semantics).
        if (prob_filled >= win_size) {
            float sum = 0;
            for (int w = 0; w < win_size; w++) sum += prob_win[w];
            if (sum / win_size > cutoff) {
                mww_reset();
                return true;
            }
        }
    }
    return false;
}

float mww_last_prob(void) {
    return last_prob_g;
}

void mww_reset(void) {
    FrontendReset(&frontend_state);
    // Clear the streaming CNN's internal state (resource variables). Without
    // this, the context of the LAST detection survives into the next arming
    // and the model re-fires at ~99% on the first inferences — an endless
    // detect → session → close → re-detect loop.
    if (resource_vars) resource_vars->ResetAll();
    feat_count  = 0;
    prob_idx    = 0;
    prob_filled = 0;
    last_prob_g = 0;
    memset(prob_win,  0, sizeof(prob_win));
    memset(feat_ring, 0, sizeof(feat_ring));
}
