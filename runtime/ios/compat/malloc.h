/* iOS port: Darwin has no <malloc.h>; the runtime only needs malloc_usable_size from it (and the usual malloc family,
 * which <stdlib.h> declares). On the include path of the iOS build only (tools/ios/build_ios.py). */
#ifndef SMO_IOS_COMPAT_MALLOC_H
#define SMO_IOS_COMPAT_MALLOC_H
#include <stdlib.h>
#include <malloc/malloc.h>
#define malloc_usable_size(p) malloc_size(p)
#endif
