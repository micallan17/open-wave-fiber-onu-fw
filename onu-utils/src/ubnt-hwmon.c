// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 Allan & Contributors

/*
 * ubnt-hwmon: lightweight native C hardware monitor for the Ubiquiti Wave
 * Fiber ONU (replaces the ubnt-ledmon + ubnt-btnmon shell loops with zero
 * process forks).
 *
 * - Drives front dual-color GPON signal LEDs (pon1..3 white/red) using direct
 *   Generic Netlink PON state queries and cached hwmon RX power reads.
 * - Monitors the physical reset button on GPIO 531 (Active-LOW):
 *     * Short press (0.4s - 4s): flash LEDs 1s and reboot.
 *     * Long press (>= 4s): alternate LEDs while held, strobe 5x on release,
 *       erase /config/open-dfp-34x-2c.conf and /config/custom.sh, and reboot.
 */

#define _GNU_SOURCE

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libmnl/libmnl.h>
#include <linux/genetlink.h>
#include <linux/pon.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>

#include "genl.h"
#include "pondev.h"

#define BTN_GPIO	"531"
#define BTN_VAL_PATH	"/sys/class/gpio/gpio531/value"
#define BTN_EXPORT_PATH	"/sys/class/gpio/export"

#define TICK_MS		200
#define LED_O5_TICKS	25	/* 5.0 s */
#define LED_RANGE_TICKS	5	/* 1.0 s */
#define LED_LOS_TICKS	2	/* 0.4 s */
#define BTN_SHORT_TICKS	2	/* 0.4 s */
#define BTN_LONG_TICKS	20	/* 4.0 s */

enum led_id {
	LED_P1_W = 0,
	LED_P2_W,
	LED_P3_W,
	LED_P1_R,
	LED_P2_R,
	LED_P3_R,
	LED_COUNT
};

static const char *const led_paths[LED_COUNT] = {
	[LED_P1_W] = "/sys/class/leds/pon1:white",
	[LED_P2_W] = "/sys/class/leds/pon2:white",
	[LED_P3_W] = "/sys/class/leds/pon3:white",
	[LED_P1_R] = "/sys/class/leds/pon1:red",
	[LED_P2_R] = "/sys/class/leds/pon2:red",
	[LED_P3_R] = "/sys/class/leds/pon3:red",
};

static volatile sig_atomic_t g_stop;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static void sleep_ms(unsigned int ms)
{
	struct timespec ts = {
		.tv_sec = ms / 1000u,
		.tv_nsec = (long)(ms % 1000u) * 1000000L,
	};

	nanosleep(&ts, NULL);
}

static void write_str(const char *path, const char *s)
{
	int fd = open(path, O_WRONLY | O_CLOEXEC);

	if (fd < 0)
		return;
	(void)!write(fd, s, strlen(s));
	close(fd);
}

static void led_init_all(void)
{
	char path[128];

	for (int i = 0; i < LED_COUNT; i++) {
		snprintf(path, sizeof(path), "%s/trigger", led_paths[i]);
		write_str(path, "none");
		snprintf(path, sizeof(path), "%s/brightness", led_paths[i]);
		write_str(path, "0");
	}
}

static void led_set(enum led_id id, bool on)
{
	char path[128];

	snprintf(path, sizeof(path), "%s/brightness", led_paths[id]);
	write_str(path, on ? "1" : "0");
}

static void leds_all(bool on)
{
	for (int i = 0; i < LED_COUNT; i++)
		led_set((enum led_id)i, on);
}

static void find_rx_hwmon(char *out, size_t cap)
{
	DIR *dir = opendir("/sys/class/hwmon");
	struct dirent *de;

	out[0] = '\0';
	if (!dir)
		return;
	while ((de = readdir(dir)) != NULL) {
		char candidate[300];

		if (de->d_name[0] == '.')
			continue;
		snprintf(candidate, sizeof(candidate),
			 "/sys/class/hwmon/%s/power2_input", de->d_name);
		if (access(candidate, R_OK) == 0) {
			snprintf(out, cap, "%s", candidate);
			break;
		}
	}
	closedir(dir);
}

static long read_sys_long(const char *path, long fallback)
{
	char buf[32];
	int fd;
	ssize_t n;

	if (!path[0])
		return fallback;
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return fallback;
	n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return fallback;
	buf[n] = '\0';
	return strtol(buf, NULL, 10);
}

struct pon_query {
	bool found;
	uint32_t state;
};

static int pon_state_cb(const struct nlmsghdr *nlh, void *data)
{
	struct pon_query *q = data;
	struct pon_dev d;

	if (pon_dev_parse(nlh, &d) == 0 && (d.have & (1u << PON_A_DEV_ONU_STATE))) {
		q->found = true;
		q->state = d.state;
	}
	return MNL_CB_OK;
}

static bool query_pon_state(struct mnl_socket *nl, uint16_t fam_id,
			    uint32_t *seq, uint32_t *state_out)
{
	char buf[MNL_SOCKET_BUFFER_SIZE];
	struct pon_query q = { 0 };

	if (!nl || !fam_id)
		return false;
	(*seq)++;
	if (genl_talk(nl, genl_request(buf, fam_id, PON_CMD_DEV_GET,
				       NLM_F_DUMP, *seq),
		      pon_state_cb, &q) != 0)
		return false;
	if (!q.found)
		return false;
	*state_out = q.state;
	return true;
}

enum led_mode {
	MODE_NONE = 0,
	MODE_O5_3,
	MODE_O5_2,
	MODE_O5_1,
	MODE_RANGING,
	MODE_LOS
};

static void update_leds(struct mnl_socket *nl, uint16_t fam_id, uint32_t *seq,
			const char *rx_path, enum led_mode *last_mode,
			int *cycle, int *next_ticks)
{
	uint32_t st = PON_ONU_STATE_O1;

	(void)query_pon_state(nl, fam_id, seq, &st);

	if (st == PON_ONU_STATE_O5) {
		long rx_uw = read_sys_long(rx_path, 0);
		enum led_mode mode;

		/* Match Ubiquiti Wave Fiber LED guide: 3 bars >= -25 dBm (~3 uW),
		 * 2 bars >= -27 dBm (~2 uW), 1 bar < -27 dBm (near -28 dBm floor).
		 */
		if (rx_uw >= 3 || rx_uw == 0)
			mode = MODE_O5_3;
		else if (rx_uw >= 2)
			mode = MODE_O5_2;
		else
			mode = MODE_O5_1;

		if (mode != *last_mode) {
			led_set(LED_P1_R, false);
			led_set(LED_P2_R, false);
			led_set(LED_P3_R, false);
			led_set(LED_P1_W, true);
			led_set(LED_P2_W, mode == MODE_O5_3 || mode == MODE_O5_2);
			led_set(LED_P3_W, mode == MODE_O5_3);
			*last_mode = mode;
		}
		*next_ticks = LED_O5_TICKS;
		return;
	}

	if (st == PON_ONU_STATE_O2 || st == PON_ONU_STATE_O3 ||
	    st == PON_ONU_STATE_O4) {
		if (*last_mode != MODE_RANGING) {
			led_set(LED_P1_R, false);
			led_set(LED_P2_R, false);
			led_set(LED_P3_R, false);
			*last_mode = MODE_RANGING;
		}
		led_set(LED_P1_W, true);
		led_set(LED_P2_W, *cycle >= 2);
		led_set(LED_P3_W, *cycle >= 3);
		*cycle = (*cycle % 3) + 1;
		*next_ticks = LED_RANGE_TICKS;
		return;
	}

	if (*last_mode != MODE_LOS) {
		led_set(LED_P1_W, false);
		led_set(LED_P2_W, false);
		led_set(LED_P3_W, false);
		*cycle = 1;
		*last_mode = MODE_LOS;
	}
	{
		bool on = (*cycle & 1) != 0;

		led_set(LED_P1_R, on);
		led_set(LED_P2_R, on);
		led_set(LED_P3_R, on);
		*cycle = on ? 0 : 1;
	}
	*next_ticks = LED_LOS_TICKS;
}

static void factory_reset_and_reboot(void)
{
	syslog(LOG_NOTICE, "Factory reset triggered via reset button");
	for (int i = 0; i < 5; i++) {
		leds_all(true);
		sleep_ms(100);
		leds_all(false);
		sleep_ms(100);
	}
	(void)mount(NULL, "/config", NULL, MS_REMOUNT, NULL);
	(void)unlink("/config/open-dfp-34x-2c.conf");
	(void)unlink("/config/custom.sh");
	sync();
	(void)mount(NULL, "/config", NULL, MS_REMOUNT | MS_RDONLY, NULL);
	reboot(RB_AUTOBOOT);
}

static void short_press_reboot(void)
{
	syslog(LOG_NOTICE, "Reboot triggered via reset button");
	leds_all(true);
	sleep_ms(1000);
	leds_all(false);
	sync();
	reboot(RB_AUTOBOOT);
}

int main(void)
{
	struct mnl_socket *nl = NULL;
	uint16_t fam_id = 0;
	char rx_path[128] = "";
	enum led_mode last_mode = MODE_NONE;
	uint32_t seq = 1;
	int cycle = 1;
	int led_countdown = 0;
	int btn_ticks = 0;
	bool btn_ready = false;

	openlog("ubnt-hwmon", LOG_PID, LOG_DAEMON);
	signal(SIGTERM, on_sig);
	signal(SIGINT, on_sig);

	led_init_all();

	if (access(BTN_VAL_PATH, R_OK) != 0) {
		write_str(BTN_EXPORT_PATH, BTN_GPIO);
		sleep_ms(100);
	}
	btn_ready = (access(BTN_VAL_PATH, R_OK) == 0);
	if (btn_ready)
		syslog(LOG_INFO, "Started Wave Fiber LED & reset button monitor (GPIO %s)",
		       BTN_GPIO);

	nl = mnl_socket_open(NETLINK_GENERIC);
	if (nl) {
		if (mnl_socket_bind(nl, 0, MNL_SOCKET_AUTOPID) < 0) {
			mnl_socket_close(nl);
			nl = NULL;
		} else if (genl_resolve(nl, PON_FAMILY_NAME, NULL, &fam_id, NULL) != 0) {
			fam_id = 0;
		}
	}
	find_rx_hwmon(rx_path, sizeof(rx_path));

	while (!g_stop) {
		/* 1. Reset button check (200 ms resolution, zero forks) */
		if (btn_ready) {
			long v = read_sys_long(BTN_VAL_PATH, 1);

			if (v == 0) {
				btn_ticks++;
				if (btn_ticks == BTN_LONG_TICKS)
					syslog(LOG_NOTICE,
					       "Hold threshold (4s) reached; factory reset armed");
				if (btn_ticks >= BTN_LONG_TICKS)
					leds_all((btn_ticks % 2) == 0);
				sleep_ms(TICK_MS);
				continue;
			}
			if (btn_ticks >= BTN_LONG_TICKS) {
				factory_reset_and_reboot();
				break;
			}
			if (btn_ticks >= BTN_SHORT_TICKS) {
				short_press_reboot();
				break;
			}
			if (btn_ticks > 0) {
				btn_ticks = 0;
				last_mode = MODE_NONE;
				led_countdown = 0;
			}
		}

		/* 2. GPON LED state machine */
		if (led_countdown <= 0) {
			if (!rx_path[0])
				find_rx_hwmon(rx_path, sizeof(rx_path));
			if (nl && !fam_id)
				(void)genl_resolve(nl, PON_FAMILY_NAME, NULL, &fam_id, NULL);
			update_leds(nl, fam_id, &seq, rx_path,
				    &last_mode, &cycle, &led_countdown);
		}
		led_countdown--;
		sleep_ms(TICK_MS);
	}

	if (nl)
		mnl_socket_close(nl);
	closelog();
	return 0;
}
