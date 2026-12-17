#pragma once

#include <stdbool.h>
#include <stdint.h>

// Start background WiFi + NTP + official NOAA (api.weather.gov) task.
void weather_noaa_start();

// Force an immediate NOAA refresh (safe to call from main loop / serial).
void weather_noaa_force_refresh();

// Optional animation preview override: -1 = live NOAA condition, 0..7 = preview scene.
void weather_noaa_set_preview(int8_t preview_idx);

// Increments whenever fresh official NOAA data is committed (triggers one crisp static print).
uint32_t weather_noaa_get_revision();

// Render animated official NOAA 94086 weather dashboard into 296x128 1bpp canvas (1=white, 0=black).
void weather_noaa_render(uint8_t *canvas_296x128, uint32_t anim_tick);
