# Included from InternetRadio.X/Makefile, so it applies to every build, also
# from MPLAB X. On Linux CPUs without ADX/BMI2, XC32 v5.00/v6.00 crash with
# "internal compiler error: Illegal instruction"; preload the shim there.
# See xc32_gmp_shim.c. The shim does nothing in programs other than the
# affected compilers, so older XC32 versions are not changed.
XC32_SHIM_DIR := $(abspath $(dir $(lastword $(MAKEFILE_LIST))))

ifneq ($(wildcard /proc/cpuinfo),)
ifneq ($(words $(sort $(shell grep -m1 '^flags' /proc/cpuinfo | grep -owE 'adx|bmi2'))),2)
XC32_SHIM_MSG := $(shell $(XC32_SHIM_DIR)/run.sh true 2>&1)
ifneq ($(wildcard $(XC32_SHIM_DIR)/xc32_gmp_shim.so),)
export LD_PRELOAD := $(XC32_SHIM_DIR)/xc32_gmp_shim.so
else
$(warning XC32 GMP shim could not be built: $(XC32_SHIM_MSG))
endif
endif
endif
