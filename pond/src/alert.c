// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 Allan & Contributors

#define _GNU_SOURCE

#include "alert.h"
#include "bus.h"
#include "prov.h"
#include "providers.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#define ALERT_STATE_FILE	"/run/onu-alert.json"
#define ALERT_POLL_S		30
#define ALERT_COOLDOWN_S	3600
#define ALERT_TIMEOUT_MS	10000
#define ALERT_RX_LOW_UW		3L	/* ~ -25.2 dBm */
#define ALERT_BOSA_HIGH_MC	75000L	/* 75.0 C */
#define ALERT_SOC_HIGH_MC	90000L	/* 90.0 C */

struct alert_cfg {
	char syslog_server[128];
	char webhook_url[256];
	bool on_o5_drop;
	bool on_optics;
	bool on_temp;
};

struct alert_job {
	char url[256];
	char body[512];
	uint64_t deadline_ms;
};

static struct alert_cfg g_cfg = {
	.syslog_server = "",
	.webhook_url = "",
	.on_o5_drop = true,
	.on_optics = true,
	.on_temp = true,
};

static struct mg_mgr *g_alert_mgr;
static struct prov_change g_alert_ch;
static time_t g_next_poll_mono;
static long long g_last_drop_count = -1;
static time_t g_cd_optics;
static time_t g_cd_temp;

static char g_last_event[32] = "";
static long long g_last_time;
static char g_last_status[64] = "";

static time_t mono_now(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return ts.tv_sec;
}

static bool extract_json_str(const char *json, const char *key,
			     char *out, size_t cap)
{
	char pat[64];
	const char *p, *q;
	size_t n = 0;

	snprintf(pat, sizeof(pat), "\"%s\":\"", key);
	p = strstr(json, pat);
	if (!p)
		return false;
	p += strlen(pat);
	for (q = p; *q && *q != '"' && n + 1 < cap; q++) {
		if (*q == '\\' && q[1])
			q++;
		out[n++] = *q;
	}
	out[n] = '\0';
	return true;
}

static bool extract_json_bool(const char *json, const char *key, bool def)
{
	char pat[64];
	const char *p;

	snprintf(pat, sizeof(pat), "\"%s\":", key);
	p = strstr(json, pat);
	if (!p)
		return def;
	p += strlen(pat);
	if (strncmp(p, "true", 4) == 0)
		return true;
	if (strncmp(p, "false", 5) == 0)
		return false;
	return def;
}

static void reload_cfg(void)
{
	char buf[1024];

	if (prov_slurp(ALERT_STATE_FILE, buf, sizeof(buf), NULL) != 0)
		return;
	g_cfg.syslog_server[0] = '\0';
	(void)extract_json_str(buf, "syslog_server", g_cfg.syslog_server,
			       sizeof(g_cfg.syslog_server));
	g_cfg.webhook_url[0] = '\0';
	(void)extract_json_str(buf, "webhook_url", g_cfg.webhook_url,
			       sizeof(g_cfg.webhook_url));
	g_cfg.on_o5_drop = extract_json_bool(buf, "on_o5_drop", true);
	g_cfg.on_optics = extract_json_bool(buf, "on_optics", true);
	g_cfg.on_temp = extract_json_bool(buf, "on_temp", true);
}

static void webhook_fn(struct mg_connection *c, int ev, void *ev_data)
{
	struct alert_job *job = c->fn_data;

	if (!job)
		return;

	if (ev == MG_EV_CONNECT) {
		struct mg_str host = mg_url_host(job->url);

		if (mg_url_is_ssl(job->url)) {
			struct mg_tls_opts opts = { .name = host };

			mg_tls_init(c, &opts);
		}
		mg_printf(c,
			  "POST %s HTTP/1.1\r\n"
			  "Host: %.*s\r\n"
			  "Content-Type: application/json\r\n"
			  "User-Agent: ReefOS-Alert/1.0\r\n"
			  "Content-Length: %u\r\n"
			  "Connection: close\r\n\r\n"
			  "%s",
			  mg_url_uri(job->url), (int)host.len, host.buf,
			  (unsigned int)strlen(job->body), job->body);
	} else if (ev == MG_EV_HTTP_MSG) {
		struct mg_http_message *hm = ev_data;
		int code = mg_http_status(hm);

		snprintf(g_last_status, sizeof(g_last_status), "HTTP %d", code);
		c->is_closing = 1;
	} else if (ev == MG_EV_POLL) {
		if (mg_millis() > job->deadline_ms) {
			snprintf(g_last_status, sizeof(g_last_status), "timeout");
			c->is_closing = 1;
		}
	} else if (ev == MG_EV_ERROR) {
		const char *err = ev_data ? (const char *)ev_data : "connect error";

		snprintf(g_last_status, sizeof(g_last_status), "%.60s", err);
		c->is_closing = 1;
	} else if (ev == MG_EV_CLOSE) {
		free(job);
		c->fn_data = NULL;
	}
}

static void fire_alert(const char *event, const char *msg)
{
	char host[64] = "reefos";
	struct alert_job *job;

	(void)gethostname(host, sizeof(host) - 1);
	host[sizeof(host) - 1] = '\0';

	syslog(LOG_WARNING, "reefos-alert [%s]: %s", event, msg);
	snprintf(g_last_event, sizeof(g_last_event), "%s", event);
	g_last_time = (long long)time(NULL);

	if (!g_cfg.webhook_url[0] || !g_alert_mgr) {
		snprintf(g_last_status, sizeof(g_last_status), "syslog only");
		return;
	}

	job = calloc(1, sizeof(*job));
	if (!job)
		return;
	snprintf(job->url, sizeof(job->url), "%s", g_cfg.webhook_url);
	snprintf(job->body, sizeof(job->body),
		 "{\"content\":\"[ReefOS - %s] %s\",\"event\":\"%s\",\"host\":\"%s\",\"message\":\"%s\"}",
		 host, msg, event, host, msg);
	job->deadline_ms = mg_millis() + ALERT_TIMEOUT_MS;
	snprintf(g_last_status, sizeof(g_last_status), "sending");
	if (!mg_http_connect(g_alert_mgr, job->url, webhook_fn, job)) {
		snprintf(g_last_status, sizeof(g_last_status), "connect failed");
		free(job);
	}
}

static long read_sys_val(const char *path, long fallback)
{
	char buf[32];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	if (fd < 0)
		return fallback;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return fallback;
	buf[n] = '\0';
	return strtol(buf, NULL, 10);
}

static void check_o5_drop(void)
{
	char buf[512];
	char *p;
	long long count = 0;

	if (prov_slurp("/run/pon-last-drop", buf, sizeof(buf), NULL) != 0)
		return;
	p = strstr(buf, "COUNT=");
	if (!p)
		return;
	count = strtoll(p + 6, NULL, 10);
	if (g_last_drop_count < 0) {
		g_last_drop_count = count;
		return;
	}
	if (count > g_last_drop_count) {
		char msg[160];

		g_last_drop_count = count;
		if (g_cfg.on_o5_drop) {
			snprintf(msg, sizeof(msg),
				 "GPON link left O5 state (drop #%lld since boot)",
				 count);
			fire_alert("o5_drop", msg);
		}
	}
}

static void check_optics_and_temp(time_t now)
{
	DIR *dir = opendir("/sys/class/hwmon");
	struct dirent *de;
	long rx_uw = -1, bosa_mc = -1000000;
	long soc_mc = read_sys_val("/sys/class/thermal/thermal_zone0/temp", -1000000);

	if (dir) {
		while ((de = readdir(dir)) != NULL) {
			char path[300];

			if (de->d_name[0] == '.')
				continue;
			snprintf(path, sizeof(path),
				 "/sys/class/hwmon/%s/power2_input", de->d_name);
			if (access(path, R_OK) == 0) {
				rx_uw = read_sys_val(path, -1);
				snprintf(path, sizeof(path),
					 "/sys/class/hwmon/%s/temp1_input", de->d_name);
				bosa_mc = read_sys_val(path, -1000000);
				break;
			}
		}
		closedir(dir);
	}

	if (g_cfg.on_optics && rx_uw > 0 && rx_uw < ALERT_RX_LOW_UW &&
	    (!g_cd_optics || now - g_cd_optics >= ALERT_COOLDOWN_S)) {
		char msg[160];

		g_cd_optics = now;
		snprintf(msg, sizeof(msg),
			 "Low optical RX power detected (%ld uW, below -25 dBm)",
			 rx_uw);
		fire_alert("optics_low", msg);
	}

	if (g_cfg.on_temp &&
	    (bosa_mc >= ALERT_BOSA_HIGH_MC || soc_mc >= ALERT_SOC_HIGH_MC) &&
	    (!g_cd_temp || now - g_cd_temp >= ALERT_COOLDOWN_S)) {
		char msg[160];

		g_cd_temp = now;
		snprintf(msg, sizeof(msg),
			 "High temperature alert (BOSA %ld.%ld C, SoC %ld.%ld C)",
			 bosa_mc / 1000, labs(bosa_mc % 1000) / 100,
			 soc_mc / 1000, labs(soc_mc % 1000) / 100);
		fire_alert("high_temp", msg);
	}
}

void alert_poll(struct mg_mgr *mgr)
{
	time_t now = mono_now();

	g_alert_mgr = mgr;
	if (g_next_poll_mono && now < g_next_poll_mono)
		return;
	g_next_poll_mono = now + ALERT_POLL_S;
	reload_cfg();
	check_o5_drop();
	check_optics_and_temp(now);
}

int prov_alerts(struct prov_buf *out)
{
	reload_cfg();
	pv_open(out, '{');
	pv_key(out, "syslog_server"); pv_str(out, g_cfg.syslog_server); pv_comma(out);
	pv_key(out, "webhook_url"); pv_str(out, g_cfg.webhook_url); pv_comma(out);
	pv_key(out, "on_o5_drop"); pv_bool(out, g_cfg.on_o5_drop); pv_comma(out);
	pv_key(out, "on_optics"); pv_bool(out, g_cfg.on_optics); pv_comma(out);
	pv_key(out, "on_temp"); pv_bool(out, g_cfg.on_temp); pv_comma(out);
	pv_key(out, "last_event");
	if (g_last_event[0]) pv_str(out, g_last_event); else pv_null(out);
	pv_comma(out);
	pv_key(out, "last_time");
	if (g_last_time > 0) pv_num(out, g_last_time); else pv_null(out);
	pv_comma(out);
	pv_key(out, "last_status");
	if (g_last_status[0]) pv_str(out, g_last_status); else pv_null(out);
	pv_close(out, '}');
	return 0;
}

static void alert_save_done(void *ctx, int code, const char *output)
{
	char err[256] = "";

	(void)ctx;
	if (code) {
		snprintf(err, sizeof(err), "%s",
			 (output && *output) ? output : "could not save alert settings");
	} else {
		reload_cfg();
	}
	prov_change_end(&g_alert_ch, code ? -EIO : 0, code ? err : "");
}

int prov_alerts_write(const char *val, char *err, size_t errcap,
		      prov_done done, void *ctx)
{
	int rc;

	if (!val || !*val) {
		snprintf(err, errcap, "empty alert payload");
		return -EINVAL;
	}
	if (strstr(val, "TEST=1")) {
		reload_cfg();
		fire_alert("test", "Test alert from ReefOS");
		return 0;
	}
	rc = prov_change_take(&g_alert_ch, done, ctx, err, errcap);
	if (rc)
		return rc;
	rc = bus_act_begin("alert_set", NULL, NULL, 0, val, alert_save_done, NULL);
	if (rc) {
		prov_change_drop(&g_alert_ch);
		snprintf(err, errcap, "alert settings could not be saved");
		return -EIO;
	}
	return -EINPROGRESS;
}
