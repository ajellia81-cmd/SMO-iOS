#ifndef SMO_IOS_NDKMEDIA_EXTRACTOR_H
#define SMO_IOS_NDKMEDIA_EXTRACTOR_H
#include "NdkMediaFormat.h"
#include "NdkMediaDataSource.h"
typedef struct AMediaExtractor AMediaExtractor;
typedef enum { AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC, AMEDIAEXTRACTOR_SEEK_NEXT_SYNC, AMEDIAEXTRACTOR_SEEK_CLOSEST_SYNC } SeekMode;
AMediaExtractor *AMediaExtractor_new(void);
media_status_t AMediaExtractor_delete(AMediaExtractor *ex);
media_status_t AMediaExtractor_setDataSourceCustom(AMediaExtractor *ex, AMediaDataSource *ds);
size_t AMediaExtractor_getTrackCount(AMediaExtractor *ex);
AMediaFormat *AMediaExtractor_getTrackFormat(AMediaExtractor *ex, size_t idx);
media_status_t AMediaExtractor_selectTrack(AMediaExtractor *ex, size_t idx);
media_status_t AMediaExtractor_unselectTrack(AMediaExtractor *ex, size_t idx);
ssize_t AMediaExtractor_readSampleData(AMediaExtractor *ex, uint8_t *buffer, size_t capacity);
ssize_t AMediaExtractor_getSampleTrackIndex(AMediaExtractor *ex);
int64_t AMediaExtractor_getSampleTime(AMediaExtractor *ex);
bool AMediaExtractor_advance(AMediaExtractor *ex);
media_status_t AMediaExtractor_seekTo(AMediaExtractor *ex, int64_t seekPosUs, SeekMode mode);
#endif
