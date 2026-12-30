// 3DS services behind plain C types.
#ifndef SYS_H
#define SYS_H

#include <stdint.h>

uint64_t sys_time_us(void);

int audio_init(void);
void audio_exit(void);
extern volatile unsigned audio_percent; // of its processor, mixing
extern volatile int audio_core;

extern uint64_t gpu_waited; // microseconds spent waiting for the GPU

extern volatile unsigned disc_waits;

// What drawing is at, for the profiler
enum { STAGE_LIST, STAGE_BATCH, STAGE_TARGET, STAGE_BEGIN, STAGE_PICTURE, STAGE_TEXTURE, STAGE_SHADOW, STAGE_FILL };
extern volatile unsigned drawing_stage;
#endif
