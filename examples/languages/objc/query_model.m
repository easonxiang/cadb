/* SPDX-License-Identifier: MIT */
#import <Foundation/Foundation.h>
#import "cadb_sample.h"

NSString *CadbQueryModel(NSString *host, uint16_t port, int32_t *errorCode)
{
    const char *host_utf8 = host.UTF8String;
    char model[256] = {0};
    int32_t result;

    if (host_utf8 == NULL) {
        result = 1; /* CADB_ERR_INVALID_ARGUMENT */
    } else {
        result = cadb_sample_query_model(host_utf8, port, model, sizeof(model));
    }
    if (errorCode != NULL) {
        *errorCode = result;
    }
    return result == 0 ? [NSString stringWithUTF8String:model] : nil;
}
