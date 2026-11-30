#ifndef SMO_IOS_NDKMEDIA_FORMAT_H
#define SMO_IOS_NDKMEDIA_FORMAT_H
#include "NdkMediaError.h"
typedef struct AMediaFormat AMediaFormat;
AMediaFormat *AMediaFormat_new(void);
media_status_t AMediaFormat_delete(AMediaFormat *f);
media_status_t AMediaFormat_copy(AMediaFormat *to, AMediaFormat *from);
bool AMediaFormat_getInt32(AMediaFormat *f, const char *name, int32_t *out);
bool AMediaFormat_getInt64(AMediaFormat *f, const char *name, int64_t *out);
bool AMediaFormat_getFloat(AMediaFormat *f, const char *name, float *out);
bool AMediaFormat_getString(AMediaFormat *f, const char *name, const char **out);
bool AMediaFormat_getRect(AMediaFormat *f, const char *name, int32_t *left, int32_t *top, int32_t *right, int32_t *bottom);
void AMediaFormat_setInt32(AMediaFormat *f, const char *name, int32_t value);
void AMediaFormat_setInt64(AMediaFormat *f, const char *name, int64_t value);
void AMediaFormat_setFloat(AMediaFormat *f, const char *name, float value);
void AMediaFormat_setString(AMediaFormat *f, const char *name, const char *value);
void AMediaFormat_setRect(AMediaFormat *f, const char *name, int32_t left, int32_t top, int32_t right, int32_t bottom);
extern const char *AMEDIAFORMAT_KEY_MIME, *AMEDIAFORMAT_KEY_DURATION, *AMEDIAFORMAT_KEY_WIDTH, *AMEDIAFORMAT_KEY_HEIGHT,
    *AMEDIAFORMAT_KEY_FRAME_RATE, *AMEDIAFORMAT_KEY_SAMPLE_RATE, *AMEDIAFORMAT_KEY_CHANNEL_COUNT,
    *AMEDIAFORMAT_KEY_COLOR_FORMAT, *AMEDIAFORMAT_KEY_STRIDE, *AMEDIAFORMAT_KEY_DISPLAY_CROP;
#endif
