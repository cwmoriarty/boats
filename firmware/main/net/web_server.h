// Configuration web server (served in both station and AP modes).

#pragma once

void web_server_start(void);
void web_server_on_sta_ip(const char *sta_ip);
