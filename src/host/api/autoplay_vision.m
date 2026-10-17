// Autoplay: what is on screen. Text recognition (Vision, offline) of the
// presented frame and a small thumbnail for change detection, so the bot can
// tell menus, dialogs, loading screens, movies and play apart.
#import "carbon_internal.h"
#import <Vision/Vision.h>

#include "autoplay_vision.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

uint8_t *gl_capture_frame(int *w, int *h, double timeout); // gl_cgl.c (GL and Metal renderers)

// Upper case, letters and digits only (umlauts folded), for tolerant matching.
static void fold(const char *in, char *out, size_t n) {
    size_t k = 0;
    for (const unsigned char *p = (const unsigned char *)in; *p && k + 2 < n; p++) {
        if (*p == 0xc3 && p[1]) { // UTF-8 umlauts
            unsigned char c = p[1];
            p++;
            const char *r = c == 0xa4 || c == 0x84 ? "A" : c == 0xb6 || c == 0x96 ? "O" : c == 0xbc || c == 0x9c ? "U" : c == 0x9f ? "SS" : "";
            while (*r && k + 1 < n) out[k++] = *r++;
            continue;
        }
        if (isalnum(*p)) out[k++] = (char)toupper(*p);
    }
    out[k] = 0;
}

// Edit distance, bounded (returns max+1 when larger).
static int distance(const char *a, const char *b, int max) {
    int la = (int)strlen(a), lb = (int)strlen(b);
    if (abs(la - lb) > max) return max + 1;
    int prev[128], cur[128];
    if (lb >= 127) return max + 1;
    for (int j = 0; j <= lb; j++) prev[j] = j;
    for (int i = 1; i <= la; i++) {
        cur[0] = i;
        int best = cur[0];
        for (int j = 1; j <= lb; j++) {
            int c = prev[j - 1] + (a[i - 1] != b[j - 1]);
            if (prev[j] + 1 < c) c = prev[j] + 1;
            if (cur[j - 1] + 1 < c) c = cur[j - 1] + 1;
            cur[j] = c;
            if (c < best) best = c;
        }
        if (best > max) return max + 1;
        memcpy(prev, cur, sizeof(int) * (lb + 1));
    }
    return prev[lb];
}

bool vision_match(const char *seen, const char *want) {
    char a[256], b[256];
    fold(seen, a, sizeof a);
    fold(want, b, sizeof b);
    if (!b[0]) return false;
    if (strstr(a, b)) return true;
    int allowed = (int)strlen(b) / 6; // OCR mistakes: one per six letters
    if (!allowed) return false;
    // compare against every window of the seen text with the wanted length
    int la = (int)strlen(a), lb = (int)strlen(b);
    if (la <= lb + allowed) return distance(a, b, allowed) <= allowed;
    for (int i = 0; i + lb <= la; i++) {
        char w[256];
        memcpy(w, a + i, (size_t)lb);
        w[lb] = 0;
        if (distance(w, b, allowed) <= allowed) return true;
    }
    return false;
}

// Thumbnail of the frame (THUMB_W x THUMB_H grey) for change detection.
static void thumbnail(const uint8_t *px, int w, int h, uint8_t out[VISION_THUMB]) {
    for (int ty = 0; ty < VISION_THUMB_H; ty++)
        for (int tx = 0; tx < VISION_THUMB_W; tx++) {
            int x0 = tx * w / VISION_THUMB_W, x1 = (tx + 1) * w / VISION_THUMB_W;
            int y0 = ty * h / VISION_THUMB_H, y1 = (ty + 1) * h / VISION_THUMB_H;
            unsigned sum = 0, n = 0;
            for (int y = y0; y < y1; y += 4)
                for (int x = x0; x < x1; x += 4) {
                    const uint8_t *p = px + ((size_t)y * w + x) * 4;
                    sum += (p[0] * 3u + p[1] * 6u + p[2]) / 10, n++;
                }
            // rows bottom-up in the capture: store top-down
            out[(VISION_THUMB_H - 1 - ty) * VISION_THUMB_W + tx] = (uint8_t)(n ? sum / n : 0);
        }
}

double vision_diff(const uint8_t a[VISION_THUMB], const uint8_t b[VISION_THUMB]) {
    unsigned long d = 0;
    for (int i = 0; i < VISION_THUMB; i++) d += (unsigned long)abs((int)a[i] - (int)b[i]);
    return (double)d / VISION_THUMB;
}

bool vision_look(struct vision *v, bool text, double timeout) {
    memset(v, 0, sizeof *v);
    int w = 0, h = 0;
    uint8_t *px = gl_capture_frame(&w, &h, timeout);
    if (!px) return false;
    v->ok = true;
    thumbnail(px, w, h, v->thumb);
    unsigned long lum = 0;
    for (int i = 0; i < VISION_THUMB; i++) lum += v->thumb[i];
    v->brightness = (double)lum / VISION_THUMB;
    if (!text) {
        free(px);
        return true;
    }
    @autoreleasepool {
        // half size, rows top-down (Vision reads upright text)
        int ow = w / 2, oh = h / 2;
        uint8_t *small = malloc((size_t)ow * oh * 4);
        for (int y = 0; y < oh; y++) {
            const uint8_t *src = px + (size_t)(h - 1 - 2 * y) * w * 4;
            uint8_t *dst = small + (size_t)y * ow * 4;
            for (int x = 0; x < ow; x++) memcpy(dst + 4 * x, src + 8 * x, 4);
        }
        CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
        CGContextRef ctx = CGBitmapContextCreate(small, ow, oh, 8, (size_t)ow * 4, cs, (CGBitmapInfo)kCGImageAlphaNoneSkipLast);
        CGImageRef img = CGBitmapContextCreateImage(ctx);
        VNImageRequestHandler *handler = [[VNImageRequestHandler alloc] initWithCGImage:img options:@{}];
        VNRecognizeTextRequest *req = [[VNRecognizeTextRequest alloc] init];
        req.recognitionLevel = VNRequestTextRecognitionLevelAccurate;
        req.recognitionLanguages = @[ @"de-DE", @"en-US" ];
        req.usesLanguageCorrection = NO;
        NSError *err = nil;
        if ([handler performRequests:@[ req ] error:&err]) {
            for (VNRecognizedTextObservation *o in req.results) {
                VNRecognizedText *t = [o topCandidates:1].firstObject;
                if (!t || v->n == VISION_MAX) continue;
                struct vision_text *e = &v->text[v->n++];
                strlcpy(e->s, t.string.UTF8String ?: "", sizeof e->s);
                CGRect b = o.boundingBox; // normalized, origin at the bottom left
                e->x = b.origin.x, e->w = b.size.width, e->h = b.size.height;
                e->y = 1 - b.origin.y - b.size.height; // top-down
                e->conf = t.confidence;
            }
        } else {
            LOGE("bot: text recognition failed: %s", err.localizedDescription.UTF8String);
        }
        [req release];
        [handler release];
        CGImageRelease(img);
        CGContextRelease(ctx);
        CGColorSpaceRelease(cs);
        free(small);
    }
    free(px);
    return true;
}

const struct vision_text *vision_find(const struct vision *v, const char *want) {
    for (int i = 0; i < v->n; i++)
        if (vision_match(v->text[i].s, want)) return &v->text[i];
    return NULL;
}

void vision_log(const struct vision *v, const char *why) {
    char buf[2048];
    size_t k = 0;
    for (int i = 0; i < v->n && k + 80 < sizeof buf; i++)
        k += (size_t)snprintf(buf + k, sizeof buf - k, "%s\"%s\"@%.2f,%.2f", i ? " " : "", v->text[i].s, v->text[i].x + v->text[i].w / 2,
                              v->text[i].y + v->text[i].h / 2);
    LOGI("bot: %s: brightness %.0f, %d texts: %s", why, v->brightness, v->n, k ? buf : "-");
}
