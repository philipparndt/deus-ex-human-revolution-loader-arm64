// Autoplay: text recognition and change detection on presented frames
// (autoplay_vision.m).
#pragma once
#include <stdbool.h>
#include <stdint.h>

#define VISION_MAX 64
#define VISION_THUMB_W 32
#define VISION_THUMB_H 18
#define VISION_THUMB (VISION_THUMB_W * VISION_THUMB_H)

struct vision_text {
    char s[128];
    double x, y, w, h; // fraction of the image, y from the top
    float conf;
};

struct vision {
    bool ok;                  // a frame was captured
    int n;
    struct vision_text text[VISION_MAX];
    uint8_t thumb[VISION_THUMB]; // grey, top-down
    double brightness;           // mean of the thumbnail, 0..255
};

// Capture the next presented frame (within timeout s); recognise text if asked.
bool vision_look(struct vision *v, bool text, double timeout);
// First text that matches want (case, umlauts, spaces and a few OCR errors ignored).
const struct vision_text *vision_find(const struct vision *v, const char *want);
bool vision_match(const char *seen, const char *want);
// Mean absolute difference of two thumbnails, 0..255.
double vision_diff(const uint8_t a[VISION_THUMB], const uint8_t b[VISION_THUMB]);
void vision_log(const struct vision *v, const char *why);
