#ifndef SF_BENCH_CLOCK_H
#define SF_BENCH_CLOCK_H

#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <time.h>
#endif

static double bench_now(void){
#ifdef _WIN32
 LARGE_INTEGER ticks;
 static LARGE_INTEGER frequency;
 if((frequency.QuadPart||QueryPerformanceFrequency(&frequency))&&
    QueryPerformanceCounter(&ticks))
  return (double)ticks.QuadPart/(double)frequency.QuadPart;
#else
 struct timespec ticks;
 if(!clock_gettime(CLOCK_MONOTONIC,&ticks))
  return (double)ticks.tv_sec+(double)ticks.tv_nsec/1e9;
#endif
 fputs("Host monotonic clock unavailable\n",stderr);
 exit(EXIT_FAILURE);
}

#endif
