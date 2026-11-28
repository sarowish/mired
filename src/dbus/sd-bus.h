// sd-bus's header, from the provider xmake's `sd-bus-provider` option
// picked: libsystemd, elogind or basu. They share sd-bus's API but install
// its header in different places.
#pragma once

#if defined(MIRED_SD_BUS_LIBSYSTEMD)
#include <systemd/sd-bus.h>
#elif defined(MIRED_SD_BUS_LIBELOGIND)
#include <elogind/sd-bus.h>
#elif defined(MIRED_SD_BUS_BASU)
#include <basu/sd-bus.h>
#else
#error "no sd-bus provider: build with xmake, which defines MIRED_SD_BUS_<provider>"
#endif
