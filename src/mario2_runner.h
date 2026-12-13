#pragma once

#include <stdbool.h>
#include <stdint.h>

// Infinite on-device generative Super Mario Bros. 2 (Subcon) platform runner
// rendered directly into the 296x128 1bpp landscape canvas with Bayer shading.
void mario2_init(uint32_t seed);

// Step simulation and render one frame into canvas_296x128 (pitch=37 bytes, 1=white, 0=black).
// manual_jump / manual_action allow optional user override; AI plays automatically when idle.
void mario2_step_and_render(
    uint8_t *canvas_296x128,
    float live_fps,
    bool manual_jump,
    bool manual_action);
