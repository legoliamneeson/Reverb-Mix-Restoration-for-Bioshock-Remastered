#ifndef SPATIAL_ATMOS_H
#define SPATIAL_ATMOS_H

#define ATMOS_MAX_DYN 16

typedef void (*atmos_log_fn)(const char *fmt, ...);

int  atmos_start(int sample_rate, atmos_log_fn log_fn);
void atmos_stop(void);
int  atmos_is_active(void);
int  atmos_max_dyn(void);

void atmos_push_bed(const float *interleaved, unsigned frames, int nch);
void atmos_push_obj(int slot, const float *in, unsigned frames, int stride,
                    float sx, float sy, float sz, int valid);

#endif
