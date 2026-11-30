// QEMU-only shims. Compiled into both builds but only linked in via --wrap for QEMU.
#include "sdkconfig.h"
#if CONFIG_LAB_PLATFORM_QEMU
#include "hal/adc_types.h"

void __wrap_adc_calc_hw_calibration_code(adc_unit_t adc_n, adc_atten_t atten)
{
    (void)adc_n;
    (void)atten;
}
#endif
