/* SPDX-License-Identifier: MIT */
#undef NDEBUG
#include "cadb/net.h"

#include <assert.h>
#include <stdio.h>

int main(void)
{
    const cadb_net_config_t config = {NULL, NULL, 0u};
    cadb_net_t *net = (cadb_net_t *)1;

    assert(cadb_net_create(&config, &net) == CADB_ERR_NOT_SUPPORTED);
    assert(net == NULL);
    puts("No built-in transport reports CADB_ERR_NOT_SUPPORTED");
    return 0;
}
