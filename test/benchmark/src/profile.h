#pragma once
/* Where the CPU is, 10,000 times a second. Build with -DPROFILE; run.py --profile
 * turns the addresses into names. */
#ifdef __cplusplus
extern "C" {
#endif
void profile_start(void);
void profile_print(void); /* and stop */
#ifdef __cplusplus
}
#endif
