/* Freestanding math.h for wasm32 builds; the host provides these. */
#pragma once
double sqrt(double); double sin(double); double cos(double); double tan(double);
double asin(double); double acos(double); double atan(double); double atan2(double, double);
double floor(double); double ceil(double); double round(double); double pow(double, double);
double exp(double); double log(double); double fmod(double, double);
float sqrtf(float); float sinf(float); float cosf(float); float tanf(float);
float asinf(float); float acosf(float); float atanf(float); float atan2f(float, float);
float floorf(float); float ceilf(float); float roundf(float); float powf(float, float);
float expf(float); float logf(float); float fmodf(float, float);
double log2(double); double hypot(double, double); float log2f(float); float hypotf(float, float);
