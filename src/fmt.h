/* pomar fmt: the formatter's interface (fmt.c). */
#ifndef PMR_FMT_H
#define PMR_FMT_H
#include "common.h"

int fmt_text(const char *src, u32 len, char **res, u32 *res_len);
int fmt_main(int argc, char **argv);   /* the pomar fmt command */

#endif
