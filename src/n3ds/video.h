#ifndef VIDEO_H
#define VIDEO_H

void video_init(void); // after gpu_init
// Shows a finished picture, if there is a new one. Returns 1 if so.
int video_vblank(void);

extern unsigned video_triangles, video_missed;

#endif
