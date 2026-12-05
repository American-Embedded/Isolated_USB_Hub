#ifndef _FUNCONFIG_H
#define _FUNCONFIG_H

#define FUNCONF_USE_DEBUGPRINTF 1
#define FUNCONF_DEBUGPRINTF_TIMEOUT 0x8000 // do not stall when no debugger is attached
#define FUNCONF_USE_HSI 1                  // 48 MHz from the internal oscillator (USB needs 48 MHz)
#define FUNCONF_ENABLE_HPE 0               // plain interrupt entry, as in ch32fun's USB examples

#endif
