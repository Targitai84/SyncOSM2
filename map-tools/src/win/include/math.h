#ifndef MM_MATH_H
#define MM_MATH_H
#include "_mm_crt.h"
#define M_PI 3.14159265358979323846
MM_IMP double sin(double); MM_IMP double cos(double); MM_IMP double tan(double);
MM_IMP double atan(double); MM_IMP double atan2(double, double);
MM_IMP double sqrt(double); MM_IMP double log(double); MM_IMP double log10(double); MM_IMP double exp(double);
MM_IMP double floor(double); MM_IMP double ceil(double); MM_IMP double fabs(double);
MM_IMP double pow(double, double); MM_IMP double fmod(double, double);
MM_IMP double cosh(double); MM_IMP double sinh(double);
double hypot(double, double);   /* crt.c */
#endif
