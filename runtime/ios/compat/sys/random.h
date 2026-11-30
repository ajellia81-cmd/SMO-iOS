/* iOS port: the iOS SDK has no <sys/random.h>. getrandom, the one call the runtime makes from it, is plat.h's Darwin
 * stand-in (arc4random_buf); getentropy comes from <unistd.h>. On the include path of the iOS build only. */
#ifndef SMO_IOS_COMPAT_SYS_RANDOM_H
#define SMO_IOS_COMPAT_SYS_RANDOM_H
#include <unistd.h>
#endif
