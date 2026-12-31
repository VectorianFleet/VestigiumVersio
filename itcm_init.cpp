// Copies the code that runs from ITCM (see vestigium_qspi.lds) out of flash. This
// must run before anything in there is called, so it is the first constructor and
// calls nothing itself. The volatile loop can't be turned into a memcpy.
#include <cstdint>
#include "stm32h7xx.h"

extern "C" uint32_t _sitcm_text[], _eitcm_text[], _siitcm_text[];

__attribute__((constructor(101), used)) static void CopyItcm()
{
    volatile uint32_t *      d = _sitcm_text;
    const volatile uint32_t *s = _siitcm_text;
    while(d < _eitcm_text)
        *d++ = *s++;
    __DSB();
    __ISB();
}
