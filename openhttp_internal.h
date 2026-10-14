#ifndef OPENHTTP_INTERNAL_H
#define OPENHTTP_INTERNAL_H

#include "openhttp.h"

#ifdef OPENHTTP_TESTING
void oh_test_fail_allocation_after(size_t successful_allocations);
void oh_test_allow_all_allocations(void);
#endif

#endif
