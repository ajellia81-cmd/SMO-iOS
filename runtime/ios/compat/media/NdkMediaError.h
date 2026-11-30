/* iOS port: the part of Android's NDK media API that runtime/android/android_movie.c uses, so that file builds unchanged
 * for iOS. The functions are implemented on AVFoundation in runtime/ios/ndkmedia_avf.m. Only what the player calls is
 * here; the semantics follow the NDK's documentation (developer.android.com/ndk/reference/group/media). */
#ifndef SMO_IOS_NDKMEDIA_ERROR_H
#define SMO_IOS_NDKMEDIA_ERROR_H
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <sys/types.h>
typedef int32_t media_status_t;
#define AMEDIA_OK 0
#define AMEDIA_ERROR_UNKNOWN (-10000)
#define AMEDIA_ERROR_UNSUPPORTED (-10003)
#define AMEDIA_ERROR_INVALID_PARAMETER (-10007)
#ifndef SMO_OFF64_T_DEFINED
#define SMO_OFF64_T_DEFINED
typedef int64_t off64_t;
#endif
#endif
