#!/usr/bin/env python3
"""Compile the production post-reset TX configuration branch with mocked I/O.

Checks production/prototype D58x and existing D4xx failure semantics.
Target streaming and register readback remain required integration checks.
"""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--driver-source', type=Path,
                    default=Path(__file__).resolve().parents[2] / 'kernel/realsense/d4xx_main.c')
args = parser.parse_args()
driver = args.driver_source.read_text()
start = driver.index('/* HKR reboot drops its MIPI TX runtime configuration. */')
end = driver.index('ds5_desc_reload_after_reset(state, dev_type);', start)
branch = driver[start:end]
prefix = r'''
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
typedef unsigned short u16;
#define DS5_DEVICE_TYPE_D58X 9
#define DS5_MIPI_SERDES_PIXEL_MODE 0x0404
struct ds5 { void *client; bool d58x_pixel_mode; };
static unsigned init_calls, descriptor_calls, warnings, rate;
static int init_error;
static int ds5_hw_init(void *client, struct ds5 *state) {
    assert(client == state); ++init_calls;
    if (init_error) return init_error;
    rate = 1200; return 0;
}
#define dev_err(...) (++warnings)
#define dev_warn(...) (++warnings)
#define ds5_write(...) (0)
static int reapply(struct ds5 *state, u16 dev_type, bool d585_proto_reset) {
    int ret;
    (void)d585_proto_reset;
'''
suffix = r'''
    ++descriptor_calls;
    return 0;
}
int main(void) {
    struct ds5 state = {0}; state.client = &state;
    for (unsigned prototype=0; prototype<2; ++prototype) {
        for (unsigned pixel=0; pixel<2; ++pixel) {
            state.d58x_pixel_mode = pixel;
            init_calls = descriptor_calls = warnings = rate = 0; init_error = 0;
            assert(reapply(&state, DS5_DEVICE_TYPE_D58X, prototype) == 0);
            assert(init_calls == 1 && rate == 1200 && descriptor_calls == 1 && warnings == 0);
            init_calls = descriptor_calls = warnings = rate = 0; init_error = -EIO;
            assert(reapply(&state, DS5_DEVICE_TYPE_D58X, prototype) == -EIO);
            assert(init_calls == 1 && descriptor_calls == 0 && rate == 0);
        }
    }
    init_calls = descriptor_calls = warnings = rate = 0; init_error = 0;
    assert(reapply(&state, 7, false) == 0);
    assert(init_calls == 1 && descriptor_calls == 1 && rate == 1200 && warnings == 0);
    init_calls = descriptor_calls = warnings = rate = 0; init_error = -EIO;
    assert(reapply(&state, 7, false) == 0);
    assert(init_calls == 1 && descriptor_calls == 1 && warnings == 1 && rate == 0);
}
'''
with tempfile.TemporaryDirectory(prefix='mipi-reset-test-') as scratch:
    source = Path(scratch) / 'reset.c'; binary = source.with_suffix('')
    source.write_text(prefix + branch + suffix)
    subprocess.run(['cc', '-std=gnu11', '-Wall', '-Wextra', '-Werror',
                    '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                    str(source), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print('PASS: D58x production/prototype, pixel/tunnel and D4xx error semantics')
