#ifndef __PROSPERO__
#define _DEFAULT_SOURCE
#endif
#include "http_client.h"
#include "realdebrid.h"
#include "util.h"
#include <arpa/inet.h>
#include <assert.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static volatile int g_stop = 0;
static int g_srv_fd = -1;

static void reply_http(int fd, const char *status, const char *body) {
    char buf[4096];
    int n = snprintf(buf, sizeof(buf),
                     "HTTP/1.1 %s\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     status, strlen(body), body);
    (void)send(fd, buf, (size_t)n, 0);
}

static void *mock_rd_thread(void *arg) {
    (void)arg;
    while (!g_stop) {
        int c = accept(g_srv_fd, NULL, NULL);
        if (c < 0) break;
        char req[4096];
        ssize_t n = recv(c, req, sizeof(req) - 1, 0);
        if (n <= 0) { close(c); continue; }
        req[n] = '\0';

        if (!strstr(req, "Authorization: Bearer VALID_KEY")) {
            reply_http(c, "401 Unauthorized", "{\"error\":\"bad_token\",\"error_code\":8}");
        } else if (strstr(req, "GET /rest/1.0/user ")) {
            reply_http(c, "200 OK", "{\"id\":77,\"username\":\"PS5Tester\",\"email\":\"t@x.com\",\"type\":\"premium\",\"premium\":864000,\"points\":500,\"expiration\":\"2027-01-01T00:00:00Z\"}");
        } else if (strstr(req, "POST /rest/1.0/unrestrict/link ")) {
            reply_http(c, "200 OK", "{\"id\":\"D1\",\"filename\":\"Archive.zip\",\"filesize\":123456,\"host\":\"1fichier.com\",\"chunks\":8,\"link\":\"https://1fichier.com/?a\",\"download\":\"https://cdn.download.real-debrid.com/d/D1/Archive.zip\"}");
        } else if (strstr(req, "POST /rest/1.0/unrestrict/folder ")) {
            reply_http(c, "200 OK", "[\"https://1fichier.com/?f1\",\"https://1fichier.com/?f2\"]");
        } else if (strstr(req, "GET /rest/1.0/downloads")) {
            reply_http(c, "200 OK", "[{\"id\":\"D1\",\"filename\":\"Archive.zip\",\"filesize\":123456,\"host\":\"1fichier.com\",\"download\":\"https://cdn.download.real-debrid.com/d/D1/Archive.zip\"}]");
        } else if (strstr(req, "DELETE /rest/1.0/downloads/delete/D1 ")) {
            reply_http(c, "204 No Content", "");
        } else if (strstr(req, "POST /rest/1.0/torrents/addMagnet ")) {
            reply_http(c, "201 Created", "{\"id\":\"T99\",\"uri\":\"https://api.real-debrid.com/rest/1.0/torrents/info/T99\"}");
        } else if (strstr(req, "PUT /rest/1.0/torrents/addTorrent ")) {
            reply_http(c, "201 Created", "{\"id\":\"T100\"}");
        } else if (strstr(req, "POST /rest/1.0/torrents/selectFiles/T99 ")) {
            reply_http(c, "204 No Content", "");
        } else if (strstr(req, "GET /rest/1.0/torrents/info/T99 ")) {
            reply_http(c, "200 OK", "{\"id\":\"T99\",\"filename\":\"Pack.rar\",\"bytes\":999,\"progress\":100,\"status\":\"downloaded\",\"links\":[\"https://real-debrid.com/d/T99A\"],\"files\":[{\"id\":1,\"path\":\"/Main/game.pkg\",\"bytes\":900,\"selected\":1},{\"id\":2,\"path\":\"/Extras/readme.txt\",\"bytes\":99,\"selected\":0}]}");
        } else if (strstr(req, "GET /rest/1.0/torrents")) {
            reply_http(c, "200 OK", "[{\"id\":\"T99\",\"filename\":\"Pack.rar\",\"bytes\":999,\"progress\":100,\"status\":\"downloaded\",\"links\":[\"https://real-debrid.com/d/T99A\"]}]");
        } else {
            reply_http(c, "404 Not Found", "{\"error\":\"not_found\"}");
        }
        close(c);
    }
    return NULL;
}

int main(void) {
    /* Classification */
    assert(rd_classify_url("https://sao1-4.download.real-debrid.com/d/ABC/file.zip") == RD_LINK_DIRECT_CDN);
    assert(rd_classify_url("https://fcdn.rdeb.io/d/XYZ/a.rar") == RD_LINK_DIRECT_CDN);
    assert(rd_classify_url("https://real-debrid.com/d/XYZ") == RD_LINK_UNRESTRICT);
    assert(rd_classify_url("https://1fichier.com/?test") == RD_LINK_UNRESTRICT);
    assert(rd_classify_url("magnet:?xt=urn:btih:0123456789abcdef") == RD_LINK_MAGNET);
    assert(rd_classify_url("not-a-url") == RD_LINK_INVALID);

    /* Start mock server */
    g_srv_fd = socket(AF_INET, SOCK_STREAM, 0);
    int on = 1;
    setsockopt(g_srv_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = 0;
    assert(bind(g_srv_fd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
    assert(listen(g_srv_fd, 8) == 0);
    socklen_t sl = sizeof(sa);
    assert(getsockname(g_srv_fd, (struct sockaddr *)&sa, &sl) == 0);
    int port = ntohs(sa.sin_port);

    pthread_t thr;
    assert(pthread_create(&thr, NULL, mock_rd_thread, NULL) == 0);

    char base[128];
    snprintf(base, sizeof(base), "http://127.0.0.1:%d/rest/1.0", port);
    rd_set_base_url(base);

    char err[256];
    rd_user_t u;
    assert(rd_get_user("BAD_KEY", "", &u, err, sizeof(err)) != 0);
    assert(strstr(err, "code 8") != NULL);

    assert(rd_get_user("VALID_KEY", "", &u, err, sizeof(err)) == 0);
    assert(strcmp(u.username, "PS5Tester") == 0);
    assert(strcmp(u.type, "premium") == 0);

    rd_download_t dl;
    assert(rd_unrestrict_link("VALID_KEY", "", "https://1fichier.com/?a", "pw", &dl, err, sizeof(err)) == 0);
    assert(strcmp(dl.filename, "Archive.zip") == 0);
    assert(dl.filesize == 123456);

    char **flinks = NULL;
    size_t fcnt = 0;
    assert(rd_unrestrict_folder("VALID_KEY", "", "https://1fichier.com/dir/1", &flinks, &fcnt, err, sizeof(err)) == 0);
    assert(fcnt == 2);
    for (size_t i = 0; i < fcnt; i++) free(flinks[i]);
    free(flinks);

    rd_download_t *dlist = NULL;
    size_t dcnt = 0;
    assert(rd_list_downloads("VALID_KEY", "", 20, &dlist, &dcnt, err, sizeof(err)) == 0);
    assert(dcnt == 1 && strcmp(dlist[0].id, "D1") == 0);
    free(dlist);
    assert(rd_delete_download("VALID_KEY", "", "D1", err, sizeof(err)) == 0);

    char tid[64];
    assert(rd_add_magnet("VALID_KEY", "", "magnet:?xt=urn:btih:abcdef", tid, sizeof(tid), err, sizeof(err)) == 0);
    assert(strcmp(tid, "T99") == 0);
    assert(rd_select_files("VALID_KEY", "", "T99", "all", err, sizeof(err)) == 0);

    rd_torrent_t ti;
    rd_torrent_file_t *tfiles = NULL;
    size_t ntfiles = 0;
    assert(rd_torrent_info_full("VALID_KEY", "", "T99", &ti, &tfiles, &ntfiles, err, sizeof(err)) == 0);
    assert(strcmp(ti.status, "downloaded") == 0 && ti.num_links == 1);
    assert(ntfiles == 2);
    assert(tfiles[0].id == 1 && strcmp(tfiles[0].path, "/Main/game.pkg") == 0 && tfiles[0].bytes == 900 && tfiles[0].selected == 1);
    assert(tfiles[1].id == 2 && strcmp(tfiles[1].path, "/Extras/readme.txt") == 0 && tfiles[1].bytes == 99 && tfiles[1].selected == 0);
    free(tfiles);
    assert(rd_select_files("VALID_KEY", "", "T99", "1,2", err, sizeof(err)) == 0);

    const char dummy_tor[] = "d8:announce15:http://test.lan4:infod4:name4:testee";
    assert(rd_add_torrent("VALID_KEY", "", dummy_tor, sizeof(dummy_tor) - 1, tid, sizeof(tid), err, sizeof(err)) == 0);
    assert(strcmp(tid, "T100") == 0);

    g_stop = 1;
    shutdown(g_srv_fd, SHUT_RDWR);
    close(g_srv_fd);
    pthread_join(thr, NULL);
    http_global_cleanup();

    printf("test_realdebrid: OK\n");
    return 0;
}
