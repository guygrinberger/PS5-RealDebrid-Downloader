#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "config.h"
#include "log.h"
#include "util.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

int main(void) {
    char tmp[] = "/tmp/ps5rd_cfg_XXXXXX";
    assert(mkdtemp(tmp) != NULL);

    config_init(tmp, "/data");
    app_config_t cfg;
    config_get(&cfg);
    assert(cfg.connections == 0);      /* default 0 = Adaptive Auto (8..64) */
    assert(cfg.auto_extract == 1);
    assert(strcmp(cfg.default_path, "/data/downloads") == 0);

    char err[128] = {0};
    const char *upd = "{\"rd_api_key\":\"MY_SECRET_TOKEN_98765\",\"connections\":99,\"max_concurrent\":5,"
                      "\"default_path\":\"/mnt/ext0/RD\",\"delete_after_extract\":true,"
                      "\"passwords\":[\"pw1\",\"pw2\"],\"favorites\":[\"/mnt/ext0/RD\"]}";
    assert(config_update_from_json(upd, err, sizeof(err)) == 0);

    config_get(&cfg);
    assert(strcmp(cfg.rd_api_key, "MY_SECRET_TOKEN_98765") == 0);
    assert(cfg.connections == 64);     /* clamped */
    assert(cfg.max_concurrent == 3);   /* clamped */
    assert(cfg.delete_after_extract == 1);
    assert(cfg.num_passwords == 2);
    assert(cfg.num_favorites == 1);

    /* Masked JSON export should never expose secret */
    char *masked = NULL;
    assert(config_to_json(&cfg, 1, &masked) == 0);
    assert(strstr(masked, "MY_SECRET_TOKEN_98765") == NULL);
    assert(strstr(masked, "\"has_api_key\":true") != NULL);
    free(masked);

    /* "__KEEP__" should preserve existing key */
    assert(config_update_from_json("{\"rd_api_key\":\"__KEEP__\",\"connections\":6}", err, sizeof(err)) == 0);
    config_get(&cfg);
    assert(strcmp(cfg.rd_api_key, "MY_SECRET_TOKEN_98765") == 0);
    assert(cfg.connections == 6);

    /* Reload from disk */
    config_init(tmp, "/data");
    config_get(&cfg);
    assert(strcmp(cfg.rd_api_key, "MY_SECRET_TOKEN_98765") == 0);
    assert(cfg.connections == 6);

    /* Explicit 0 (Auto) is preserved and negative values clamp to 0 */
    assert(config_update_from_json("{\"connections\":-5}", err, sizeof(err)) == 0);
    config_get(&cfg);
    assert(cfg.connections == 0);

    char f[512];
    snprintf(f, sizeof(f), "%s/config.json", tmp);
    unlink(f);
    rmdir(tmp);
    printf("test_config: OK\n");
    return 0;
}
