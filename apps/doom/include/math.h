#ifndef SF_DOOM_MATH_H
#define SF_DOOM_MATH_H
/* 仅实现 DOOM 用到的实数函数；不使用 libm，避免扩大运行时导出。 */
double sin(double x);
double cos(double x);
double tan(double x);
double atan(double x);
double atan2(double y, double x);
double asin(double x);
double acos(double x);
double sqrt(double x);
double fabs(double x);
double floor(double x);
double ceil(double x);
double fmod(double x, double y);
double pow(double base, double exponent);
#endif
