/* SPDX-License-Identifier: GPL-2.0-only */
/* SPDX-FileCopyrightText: 2026 Allan & Contributors */

/*
 * Proactive SFU event alerting: watches for real O5 drops, low optical RX
 * power, and high BOSA/SoC temperature, logs to syslog (forwarding to any
 * configured remote syslog server), and posts async JSON webhooks via
 * Mongoose's built-in HTTP/TLS client.
 */

#ifndef POND_ALERT_H
#define POND_ALERT_H

#include "mongoose.h"
#include "prov.h"

void alert_poll(struct mg_mgr *mgr);
int prov_alerts(struct prov_buf *out);
int prov_alerts_write(const char *val, char *err, size_t errcap,
		      prov_done done, void *ctx);

#endif
