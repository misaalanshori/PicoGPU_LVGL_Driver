/* The scenes of the benchmark, as pictures */
#include "host.h"
#include "benchmark/src/scenes.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv) {
    host_start(argc, argv);
    const char *only = getenv("ONLY");
    for (int i = 0; i < scenes_count(); i++) {
        if (only && !strstr(scenes_name(i), only)) continue;
        scenes_open(i);
        for (int k = 0; k < 24; k++) {
            scenes_step();
            host_run(35);
            if (k % 8 != 3) continue;
            printf("PICTURE %s-%d\n", scenes_name(i), k);
            host_record();
        }
    }
    host_finish();
    return 0;
}
