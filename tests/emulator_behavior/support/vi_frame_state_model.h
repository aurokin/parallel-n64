#ifndef VI_FRAME_STATE_MODEL_H
#define VI_FRAME_STATE_MODEL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* One renderer's VI frame state (vi_frame_state.hpp), for C tests. */
void vi_model_power_on(void);
/* Advances one VI frame; returns whether it was drawn, with its noise seed. */
int vi_model_scanout(int origin_zero, int blank, int invalid, uint32_t *noise_frame);
void vi_model_get(unsigned char *out);
void vi_model_set(const unsigned char *in);
size_t vi_model_payload_size(void);

#ifdef __cplusplus
}
#endif

#endif
