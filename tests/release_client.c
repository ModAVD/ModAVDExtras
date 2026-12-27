/* This file is compiled against the *released* header, linked to the candidate.
 * SPDX-License-Identifier: LGPL-3.0-or-later */
#include <stdio.h>
#include <string.h>
#include "modavd_extras.h"

int main(void)
{
    const unsigned char expected[] = {3,2,1,4,65,33,17,129};
    unsigned char data[8] = {0};
    modavd_frame_info info = {0};
    modavd_open_params params = {0};
    modavd_handle handle = NULL;
    info.size = sizeof(info);
    params.size = sizeof(params);
    params.flags = MODAVD_OPEN_NO_START;
    params.console_port = 65138;
    if (modavd_api_version() < MODAVD_API_VERSION ||
        modavd_parse_console_port("emulator-65138") != params.console_port ||
        modavd_open(&params, &handle) != MODAVD_OK || !handle) return 1;
    int rc = modavd_capture(handle, 0, MODAVD_FMT_RGBA, 0, data, sizeof(data), &info);
    modavd_close(handle);
    if (rc != MODAVD_OK || info.width != 2 || info.height != 1 || info.stride != 8 ||
        info.frame_number != 7 || info.timestamp_us != 1234567 || memcmp(data, expected, sizeof(data))) {
        fputs("legacy client's captured frame did not match\n", stderr);
        return 1;
    }
    puts("released client opened, captured expected RGBA and metadata, and closed");
    return 0;
}
