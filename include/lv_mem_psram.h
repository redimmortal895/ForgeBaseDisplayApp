#pragma once
#include <stddef.h>
#include <stdlib.h>
#include <esp_heap_caps.h>

/*
 * Verlegt den LVGL-Widget-Heap in den 8 MB OPI PSRAM.
 * Haelt den wertvollen internen SRAM frei fuer WLAN, TCP/IP, HTTP, OTA,
 * RGB-LCD-Bounce-Buffer und schnelle Draw-Buffer.
 */
static inline void *fb_lv_malloc(size_t size) {
  void *p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = malloc(size);
  return p;
}

static inline void *fb_lv_realloc(void *ptr, size_t size) {
  void *p = heap_caps_realloc(ptr, size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (!p) p = realloc(ptr, size);
  return p;
}

static inline void fb_lv_free(void *ptr) {
  free(ptr);
}
