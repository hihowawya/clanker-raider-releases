/* Stands in for Discord in the macOS install test: records its arguments,
 * the Drover environment and whether libdrover got loaded. */
#include <mach-o/dyld.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    const char *out = getenv("HOME");
    char path[1024];
    snprintf(path, sizeof(path), "%s/fakediscord-report.txt", out ? out : "/tmp");
    FILE *f = fopen(path, "w");
    if (!f)
        return 1;
    for (int i = 1; i < argc; i++)
        fprintf(f, "arg=%s\n", argv[i]);
    const char *vars[] = {"DROVER_PROXY", "DROVER_PACKET", "http_proxy", "ALL_PROXY", "DYLD_INSERT_LIBRARIES"};
    for (unsigned i = 0; i < sizeof(vars) / sizeof(vars[0]); i++)
        fprintf(f, "env %s=%s\n", vars[i], getenv(vars[i]) ? getenv(vars[i]) : "(unset)");
    int loaded = 0;
    for (uint32_t i = 0; i < _dyld_image_count(); i++)
        if (strstr(_dyld_get_image_name(i), "libdrover.dylib"))
            loaded = 1;
    fprintf(f, "libdrover_loaded=%d\n", loaded);
    fclose(f);
    return 0;
}
