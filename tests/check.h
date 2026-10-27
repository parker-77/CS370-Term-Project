/* Minimal test helpers: a failed CHECK prints where it failed and keeps going. */
#ifndef CHECK_H
#define CHECK_H

#include <stdint.h>
#include <stdio.h>

static int check_failures;

#define CHECK(cond)                                                       \
	do {                                                              \
		if (!(cond)) {                                            \
			fprintf(stderr, "%s:%d: CHECK failed: %s\n",      \
				__FILE__, __LINE__, #cond);               \
			check_failures++;                                 \
		}                                                         \
	} while (0)

#define RUN(test)                                                         \
	do {                                                              \
		int before_ = check_failures;                             \
		test();                                                   \
		printf("%-44s %s\n", #test,                               \
		       check_failures == before_ ? "ok" : "FAIL");        \
	} while (0)

#define MS(x) ((int64_t)(x) * 1000000)

#endif
