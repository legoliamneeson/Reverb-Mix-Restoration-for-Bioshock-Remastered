#ifndef SPATIAL_ATMOS_H
#define SPATIAL_ATMOS_H

#define ATMOS_MAX_DYN  64
#define ATMOS_POSITIONAL_VOICES 64
#define ATMOS_MAX_VOICES (ATMOS_POSITIONAL_VOICES + 8)
#define ATMOS_MAX_BEDS 1

#define ATMOS_MODE_AUTO         0
#define ATMOS_MODE_HOME_THEATER 1
#define ATMOS_MODE_HEADPHONES   2

typedef void (*atmos_log_fn)(const char *fmt, ...);

int  atmos_start(int sample_rate, atmos_log_fn log_fn);
void atmos_stop(void);
int  atmos_is_active(void);
int  atmos_max_dyn(void);
int  atmos_is_headphones(void);

void atmos_set_output_mode(int mode);
void atmos_set_center_fill(float gain);
void atmos_set_height_gain(float gain);
void atmos_set_dyn_gain_db(float db);
void atmos_set_bed_gain_db(float db);
void atmos_set_turn_smooth_ms(float ms);
void atmos_push_bed(const float *interleaved, unsigned frames, int nch);
void atmos_mix_source(int slot, const float *in, float *out, unsigned len,
                      int inch, int outch, float x, float y, float z, int valid,
                      float gain, float *current, float *send);
int atmos_obj_pending(int slot);
void atmos_reset_obj(int slot);

#endif
