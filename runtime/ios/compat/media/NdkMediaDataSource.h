#ifndef SMO_IOS_NDKMEDIA_DATASOURCE_H
#define SMO_IOS_NDKMEDIA_DATASOURCE_H
#include "NdkMediaError.h"
typedef struct AMediaDataSource AMediaDataSource;
typedef ssize_t (*AMediaDataSourceReadAt)(void *userdata, off64_t offset, void *buffer, size_t size);
typedef ssize_t (*AMediaDataSourceGetSize)(void *userdata);
typedef void (*AMediaDataSourceClose)(void *userdata);
AMediaDataSource *AMediaDataSource_new(void);
void AMediaDataSource_delete(AMediaDataSource *ds);
void AMediaDataSource_setUserdata(AMediaDataSource *ds, void *userdata);
void AMediaDataSource_setReadAt(AMediaDataSource *ds, AMediaDataSourceReadAt f);
void AMediaDataSource_setGetSize(AMediaDataSource *ds, AMediaDataSourceGetSize f);
void AMediaDataSource_setClose(AMediaDataSource *ds, AMediaDataSourceClose f);
#endif
