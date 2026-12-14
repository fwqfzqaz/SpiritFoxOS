#ifndef SF_DOOM_SYS_TIME_H
#define SF_DOOM_SYS_TIME_H
struct timeval { long tv_sec; long tv_usec; };
struct timezone { int tz_minuteswest; int tz_dsttime; };
int gettimeofday(struct timeval *time, struct timezone *zone);
#endif
