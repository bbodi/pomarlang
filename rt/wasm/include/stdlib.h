/* Freestanding stdlib.h for wasm32 builds. */
#pragma once
#include <stddef.h>
void abort(void) __attribute__((noreturn));
