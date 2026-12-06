#ifndef RECOMP_HAL_H
#define RECOMP_HAL_H

#include <stdint.h>

typedef struct HalVertex {
    float x, y, z, rhw;
    uint32_t diffuse;  /* D3DCOLOR: 0xAARRGGBB */
    uint32_t specular; /* D3DCOLOR: 0xFFRRGGBB (alpha = vertex fog factor) */
    float u, v;
    float u2, v2;
} HalVertex;

typedef struct HalInput {
    uint8_t keys[256];     /* DirectInput DIK_* state (0x80 = pressed) */
    int32_t mouse_dx;
    int32_t mouse_dy;
    uint8_t mouse_btn[4];  /* 0x80 = pressed */
    int     quit_requested;
} HalInput;

/* Lifecycle */
int  hal_init(int width, int height, const char *title, int headless, const char *screenshot_path, int max_frames);
void hal_shutdown(void);

/* Input */
void hal_poll_input(HalInput *out);

/* Textures (RGBA8888, tex_id >= 1) */
uint32_t hal_alloc_texture_id(void);
void hal_free_texture_id(uint32_t tex_id);
void hal_upload_texture(uint32_t tex_id, int width, int height, const uint8_t *rgba8);

/* Rendering (D3D7-compatible subset) */
void hal_clear(uint32_t flags, uint32_t argb, float z);
void hal_set_viewport(int x, int y, int w, int h);
void hal_set_texture(int stage, uint32_t tex_id);
void hal_set_render_state(uint32_t state, uint32_t value);
void hal_set_texture_stage_state(int stage, uint32_t type, uint32_t value);
void hal_draw_tlverts(uint32_t prim_type, const HalVertex *verts, uint32_t vcount,
                      const uint16_t *indices, uint32_t icount);
void hal_draw_backbuffer_2d(uint32_t tex_id);
/* Returns 1 if max_frames reached or user quit */
int  hal_present(void);
uint32_t hal_get_time_ms(void);
int  hal_pop_win32_key(uint32_t *out_vk, int *out_down, int remove);
void hal_get_mouse_pos(int *out_x, int *out_y);
void hal_set_mouse_pos(int x, int y);
int  hal_get_vk_down(uint32_t vk);
int  hal_quit_requested(void);

/* Audio mixer (DirectSound -> SDL2 Audio / PS4 SceAudioOut) */
uint32_t hal_audio_create_buffer(uint32_t sample_rate, uint32_t channels, uint32_t bits_per_sample);
void hal_audio_upload_pcm(uint32_t buf_id, const uint8_t *data, uint32_t bytes);
void hal_audio_queue_pcm(uint32_t buf_id, const uint8_t *data, uint32_t bytes);
uint32_t hal_audio_queued_bytes(uint32_t buf_id);
void hal_audio_play(uint32_t buf_id, int loop);
void hal_audio_stop(uint32_t buf_id);
void hal_audio_set_volume(uint32_t buf_id, int32_t dsound_mb); /* -10000..0 hundredths of dB */
void hal_audio_set_volume_linear(uint32_t buf_id, float vol);  /* 0.0..1.0 */
void hal_audio_set_pan(uint32_t buf_id, int32_t dsound_pan);   /* -10000..10000 */
void hal_audio_set_frequency(uint32_t buf_id, uint32_t hz);
void hal_audio_set_play_pos(uint32_t buf_id, uint32_t byte_pos);
int  hal_audio_is_playing(uint32_t buf_id);
uint32_t hal_audio_get_play_pos(uint32_t buf_id);
void hal_audio_destroy_buffer(uint32_t buf_id);

#endif /* RECOMP_HAL_H */
