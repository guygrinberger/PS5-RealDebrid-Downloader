#include "util.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    /* JSON parser */
    json_val_t *j = json_parse("{\"name\":\"PS5\\u0020Drop\",\"ok\":true,\"n\":42,\"arr\":[1,\"two\",null,false]}");
    assert(j != NULL && j->type == JSON_OBJ);
    assert(strcmp(json_as_str(json_obj_get(j, "name"), ""), "PS5 Drop") == 0);
    assert(json_as_bool(json_obj_get(j, "ok"), 0) == 1);
    assert(json_as_i64(json_obj_get(j, "n"), 0) == 42);
    const json_val_t *arr = json_obj_get(j, "arr");
    assert(json_arr_len(arr) == 4);
    assert(json_as_i64(json_arr_get(arr, 0), 0) == 1);
    assert(strcmp(json_as_str(json_arr_get(arr, 1), ""), "two") == 0);
    assert(json_as_bool(json_arr_get(arr, 3), 1) == 0);
    json_free(j);
    assert(json_parse("{bad json") == NULL);

    /* URL helpers */
    char enc[128], dec[128];
    assert(url_encode("https://real-debrid.com/d/AB CD?x=1", enc, sizeof(enc)) > 0);
    assert(url_decode(enc, dec, sizeof(dec)) > 0);
    assert(strcmp(dec, "https://real-debrid.com/d/AB CD?x=1") == 0);

    assert(url_is_local("http://127.0.0.1:8190/test") == 1);
    assert(url_is_local("http://192.168.1.42:8080/a") == 1);
    assert(url_is_local("http://localhost/x") == 1);
    assert(url_is_local("https://api.real-debrid.com/rest/1.0/user") == 0);

    /* Filename & archives */
    char fn[128], base[128];
    sanitize_filename("../../evil:name*?.zip", fn, sizeof(fn));
    assert(strcmp(fn, "evil_name__.zip") == 0);
    assert(is_archive_filename("Game.Pack.rar") == 1);
    assert(is_archive_filename("backup.tar.xz") == 1);
    assert(is_archive_filename("homebrew.7z") == 1);
    assert(is_archive_filename("game.pkg") == 0);
    assert(is_split_archive_secondary("pack.part01.rar") == 0);
    assert(is_split_archive_secondary("pack.part02.rar") == 1);
    assert(is_split_archive_secondary("pack.r00") == 1);
    assert(is_split_archive_secondary("pack.zip.001") == 0);
    assert(is_split_archive_secondary("pack.zip.002") == 1);

    archive_strip_ext("Cool_Pack.tar.gz", base, sizeof(base));
    assert(strcmp(base, "Cool_Pack") == 0);
    archive_strip_ext("Multi.part01.rar", base, sizeof(base));
    assert(strcmp(base, "Multi") == 0);

    /* Secret masking */
    char masked[256];
    mask_secrets("Authorization: Bearer SUPERSECRET123 api_key=MYKEY999 https://user:pass@host/x", masked, sizeof(masked));
    assert(strstr(masked, "SUPERSECRET123") == NULL);
    assert(strstr(masked, "MYKEY999") == NULL);
    assert(strstr(masked, "pass") == NULL);
    assert(strstr(masked, "***") != NULL);

    /* FIPS 180-4 SHA-256 test vectors */
    char hex[65];
    sha256_bytes("", 0, hex);
    assert(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);
    sha256_bytes("abc", 3, hex);
    assert(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);

    printf("test_util: OK\n");
    return 0;
}
