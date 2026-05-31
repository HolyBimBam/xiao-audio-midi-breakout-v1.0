// Minimal CMSIS DSP shim for Synth_Dexed on RP2350 / arduino-pico.
//
// Synth_Dexed pulls in <arm_math.h> (CMSIS DSP). Arduino-Pico doesn't
// ship CMSIS DSP for the RP2350 framework path. Synth_Dexed only uses
// a small subset of CMSIS DSP, all of which can be implemented as
// inline C with no SIMD; -O3 generates competitive code on Cortex-M33.
//
// Functions used (across dexed.cpp + compressor.h):
//   arm_fill_f32, arm_float_to_q15
//   arm_scale_f32, arm_mult_f32, arm_sub_f32, arm_offset_f32
//   arm_biquad_cascade_df1_init_f32, arm_biquad_cascade_df1_f32
//
// Plus the typedefs (q15_t, q31_t, float32_t) and the biquad struct.

#pragma once

#include <stdint.h>

typedef int16_t q15_t;
typedef int32_t q31_t;
typedef float   float32_t;

typedef struct {
    uint32_t numStages;
    float32_t *pState;        // 4 * numStages
    const float32_t *pCoeffs; // 5 * numStages: b0, b1, b2, a1, a2
} arm_biquad_casd_df1_inst_f32;

#ifdef __cplusplus
extern "C" {
#endif

static inline void arm_fill_f32(float value, float *dst, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) dst[i] = value;
}

static inline void arm_float_to_q15(const float *src, q15_t *dst, uint32_t n) {
    // CMSIS multiplies by 32768, rounds, and saturates to int16.
    for (uint32_t i = 0; i < n; ++i) {
        float v = src[i] * 32768.0f;
        if (v >  32767.0f) v =  32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        dst[i] = (q15_t)(v >= 0 ? v + 0.5f : v - 0.5f);
    }
}

static inline void arm_scale_f32(const float *src, float scale,
                                 float *dst, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) dst[i] = src[i] * scale;
}

static inline void arm_mult_f32(const float *a, const float *b,
                                float *dst, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) dst[i] = a[i] * b[i];
}

static inline void arm_sub_f32(const float *a, const float *b,
                               float *dst, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) dst[i] = a[i] - b[i];
}

static inline void arm_offset_f32(const float *src, float offset,
                                  float *dst, uint32_t n) {
    for (uint32_t i = 0; i < n; ++i) dst[i] = src[i] + offset;
}

static inline void arm_biquad_cascade_df1_init_f32(
        arm_biquad_casd_df1_inst_f32 *S,
        uint8_t numStages,
        const float32_t *pCoeffs,
        float32_t *pState) {
    S->numStages = numStages;
    S->pState    = pState;
    S->pCoeffs   = pCoeffs;
    // Clear state (4 floats per stage: x[n-1], x[n-2], y[n-1], y[n-2])
    for (uint32_t i = 0; i < 4u * numStages; ++i) pState[i] = 0.0f;
}

static inline void arm_biquad_cascade_df1_f32(
        const arm_biquad_casd_df1_inst_f32 *S,
        const float32_t *pSrc,
        float32_t *pDst,
        uint32_t blockSize) {
    // Direct Form I biquad cascade. Per-stage coefficients in CMSIS
    // order: b0, b1, b2, a1, a2 (a0 implicit = 1, a1/a2 already negated).
    float *state = S->pState;
    const float *coeffs = S->pCoeffs;
    const float *src = pSrc;
    float *dst = pDst;

    for (uint32_t s = 0; s < S->numStages; ++s) {
        float b0 = coeffs[0], b1 = coeffs[1], b2 = coeffs[2];
        float a1 = coeffs[3], a2 = coeffs[4];
        float x1 = state[0], x2 = state[1], y1 = state[2], y2 = state[3];
        for (uint32_t i = 0; i < blockSize; ++i) {
            float x0 = src[i];
            float y0 = b0 * x0 + b1 * x1 + b2 * x2 + a1 * y1 + a2 * y2;
            dst[i] = y0;
            x2 = x1; x1 = x0;
            y2 = y1; y1 = y0;
        }
        state[0] = x1; state[1] = x2; state[2] = y1; state[3] = y2;
        coeffs += 5;
        state  += 4;
        // After stage 0 we feed our own output into the next stage.
        src = dst;
    }
}

#ifdef __cplusplus
}
#endif
