#pragma once
#include <stddef.h>
#include <stdint.h>

struct racer_enc;
/* JPEG quality 10-100 (driver uses 95). Frames where much of the screen changed use q_lo, then
 * those tiles are re-sent at q_hi once things settle; q_lo == q_hi turns that off. */
struct racer_enc *racer_enc_new(int w, int h, int q_hi, int q_lo);
void racer_enc_free(struct racer_enc *e);
void racer_enc_reset(struct racer_enc *e); /* screen just powered on: next two frames go out whole */
void racer_dqt_payload(uint8_t out[138], int quality);
/* Quality of the frame racer_encode_frame() last returned: the screen must have that table. */
int racer_enc_quality(const struct racer_enc *e);
/* Per-channel colour table ([0] red, [1] green, [2] blue) applied before encoding, e.g. for
 * Night Light; NULL turns it off. The next two frames are sent whole. */
void racer_enc_set_lut(struct racer_enc *e, const uint8_t lut[3][256]);
/* Encode the tiles of a BGRX frame the screen's back buffer doesn't have yet (all if force_all).
 * Returns the bulk payload length in out, or 0 if nothing changed / out too small. */
size_t racer_encode_frame(struct racer_enc *e, const uint8_t *bgrx, int stride, int force_all,
                          uint8_t *out, size_t cap);
