/*
 * Copyright (C) 2012 The Android Open Source Project
 * Copyright (C) 2014 The CyanogenMod Project
 * Copyright (C) 2017 The Lineage Project
 * Copyright (C) 2014-2015 Andreas Schneider <asn@cryptomilk.org>
 * Copyright (C) 2014-2015 Christopher N. Hesse <raymanfx@gmail.com>
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <malloc.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/types.h>
#include <sys/stat.h>

#define LOG_TAG "SCX35PowerHAL"
/* #define LOG_NDEBUG 0 */
#include <utils/Log.h>

#include <hardware/hardware.h>
#include <hardware/power.h>

#define PARAM_MAXLEN      10

#define CPU_SYSFS_PATH      "/sys/devices/system/cpu"
#define CPUFREQ_SYSFS_PATH  CPU_SYSFS_PATH "/cpufreq/"

#define SCALING_GOVERNOR_PATH   CPU_SYSFS_PATH "/cpu0/cpufreq/scaling_governor"
#define SCALING_MAX_FREQ_PATH   CPU_SYSFS_PATH "/cpu0/cpufreq/scaling_max_freq"
#define SCALING_MIN_FREQ_PATH   CPU_SYSFS_PATH "/cpu0/cpufreq/scaling_min_freq"
#define CPU_NUM_MIN_LIMIT_PATH  CPU_SYSFS_PATH "/cpuhotplug/cpu_num_min_limit"
#define GPU_MIN_LIMIT_PATH      "/sys/power/gpufreq_min_limit"
#define PANEL_BRIGHTNESS        "/sys/class/backlight/panel/brightness"

/* Interactive governor */
#define HISPEED_FREQ_PATH       "/hispeed_freq"
#define IO_IS_BUSY_PATH         "/io_is_busy"
#define TARGET_LOADS_PATH       "/target_loads"
#define GO_HISPEED_LOAD_PATH    "/go_hispeed_load"
#define MIN_SAMPLE_TIME_PATH    "/min_sample_time"
#define BOOSTPULSE_PATH         "/boostpulse"

struct samsung_power_module {
	struct power_module base;
	pthread_mutex_t lock;
	int boostpulse_fd;
	char cpu_hispeed_freq[10];
	char cpu_min_freq[10];
	char cpu_max_freq[10];
	char *touchscreen_power_path;
	char *touchkey_power_path;
	bool touchkey_blocked;
};

static char governor[20];
static char CPU_INTERACTIVE_PATH[80];

enum power_profile_e {
	PROFILE_POWER_SAVE = 0,
	PROFILE_BALANCED,
	PROFILE_HIGH_PERFORMANCE
};
static enum power_profile_e current_power_profile = PROFILE_HIGH_PERFORMANCE;

/**********************************************************
 *** HELPER FUNCTIONS
 **********************************************************/

static int sysfs_read(const char *path, char *s, int num_bytes)
{
	char errno_str[64];
	int len;
	int ret = 0;
	int fd;

	fd = open(path, O_RDONLY);
	if (fd < 0) {
		strerror_r(errno, errno_str, sizeof(errno_str));
		ALOGE("Error opening %s: %s\n", path, errno_str);
		return -1;
	}

	len = read(fd, s, num_bytes - 1);
	if (len < 0) {
		strerror_r(errno, errno_str, sizeof(errno_str));
		ALOGE("Error reading from %s: %s\n", path, errno_str);
		ret = -1;
	} else {
		s[len] = '\0';
	}

	close(fd);

	return ret;
}

static void sysfs_write(const char *path, const char *s)
{
	char errno_str[64];
	int len;
	int fd;

	fd = open(path, O_WRONLY);
	if (fd < 0) {
		strerror_r(errno, errno_str, sizeof(errno_str));
		ALOGE("Error opening %s: %s\n", path, errno_str);
		return;
	}

	len = write(fd, s, strlen(s));
	if (len < 0) {
		strerror_r(errno, errno_str, sizeof(errno_str));
		ALOGE("Error writing to %s: %s\n", path, errno_str);
	}

	close(fd);
}

static int get_scaling_governor(void)
{
	if (sysfs_read(SCALING_GOVERNOR_PATH, governor, sizeof(governor)) == -1)
		return -1;

	/* Strip newline at the end. */
	int len = strlen(governor);
	len--;
	while (len >= 0 && (governor[len] == '\n' || governor[len] == '\r'))
		governor[len--] = '\0';

	return 0;
}

static void get_cpu_interactive_paths(void)
{
	if (get_scaling_governor() == 0) {
		if (strncmp(governor, "interactive", 11) == 0 ||
		    strncmp(governor, "intelliactive", 13) == 0) {
			snprintf(CPU_INTERACTIVE_PATH, sizeof(CPU_INTERACTIVE_PATH),
				 "%s%s", CPUFREQ_SYSFS_PATH, governor);
			ALOGI("Current interactive governor is: %s", governor);
		}
	}
}

static void cpu_interactive_read(const char *param, char s[PARAM_MAXLEN])
{
	char path[PATH_MAX];

	if (!CPU_INTERACTIVE_PATH[0])
		return;

	snprintf(path, sizeof(path), "%s%s", CPU_INTERACTIVE_PATH, param);
	sysfs_read(path, s, PARAM_MAXLEN);
}

static void cpu_interactive_write(const char *param, const char *s)
{
	char path[PATH_MAX];

	if (!CPU_INTERACTIVE_PATH[0])
		return;

	snprintf(path, sizeof(path), "%s%s", CPU_INTERACTIVE_PATH, param);
	sysfs_write(path, s);
}

static int read_panel_brightness(void)
{
	char panel_brightness[8];
	int read_status;

	read_status = sysfs_read(PANEL_BRIGHTNESS, panel_brightness,
				 sizeof(panel_brightness));
	if (read_status < 0) {
		ALOGE("%s: Failed to read panel brightness from %s!\n",
		      __func__, PANEL_BRIGHTNESS);
		return -1;
	}

	return atoi(panel_brightness);
}

static int boostpulse_open(struct samsung_power_module *samsung_pwr)
{
	char path[PATH_MAX];

	if (!CPU_INTERACTIVE_PATH[0])
		return -1;

	pthread_mutex_lock(&samsung_pwr->lock);
	if (samsung_pwr->boostpulse_fd < 0) {
		snprintf(path, sizeof(path), "%s%s",
			 CPU_INTERACTIVE_PATH, BOOSTPULSE_PATH);
		samsung_pwr->boostpulse_fd = open(path, O_WRONLY);
		if (samsung_pwr->boostpulse_fd < 0) {
			ALOGE("Error opening %s: %s\n", path, strerror(errno));
		}
	}
	pthread_mutex_unlock(&samsung_pwr->lock);

	return samsung_pwr->boostpulse_fd;
}

static void send_boostpulse(struct samsung_power_module *samsung_pwr)
{
	int fd = boostpulse_open(samsung_pwr);
	int len;

	if (fd < 0)
		return;

	len = write(fd, "1", 1);
	if (len < 0) {
		ALOGE("Error writing to boostpulse: %s", strerror(errno));
		pthread_mutex_lock(&samsung_pwr->lock);
		close(samsung_pwr->boostpulse_fd);
		samsung_pwr->boostpulse_fd = -1;
		pthread_mutex_unlock(&samsung_pwr->lock);
	}
}

/**********************************************************
 *** POWER FUNCTIONS
 **********************************************************/

static void set_power_profile(struct samsung_power_module *samsung_pwr,
                              enum power_profile_e profile)
{
	if (current_power_profile == profile)
		return;

	ALOGV("%s: profile=%d", __func__, profile);

	switch (profile) {
	case PROFILE_POWER_SAVE:
		sysfs_read(SCALING_MIN_FREQ_PATH, samsung_pwr->cpu_min_freq,
			   sizeof(samsung_pwr->cpu_min_freq));
		sysfs_write(SCALING_MAX_FREQ_PATH, samsung_pwr->cpu_min_freq);
		ALOGD("%s: set powersave mode", __func__);
		break;
	case PROFILE_BALANCED:
		cpu_interactive_read(HISPEED_FREQ_PATH, samsung_pwr->cpu_hispeed_freq);
		sysfs_write(SCALING_MAX_FREQ_PATH, samsung_pwr->cpu_hispeed_freq);
		ALOGD("%s: set balanced mode", __func__);
		break;
	case PROFILE_HIGH_PERFORMANCE:
		sysfs_write(SCALING_MAX_FREQ_PATH, samsung_pwr->cpu_max_freq);
		ALOGD("%s: set performance mode", __func__);
		break;
	}

	current_power_profile = profile;
}

static void find_input_nodes(struct samsung_power_module *samsung_pwr, const char *dir)
{
	const char filename[] = "name";
	char errno_str[64];
	struct dirent *de;
	char file_content[20];
	char *path = NULL;
	char *node_path = NULL;
	size_t pathsize;
	size_t node_pathsize;
	DIR *d;

	d = opendir(dir);
	if (d == NULL)
		return;

	while ((de = readdir(d)) != NULL) {
		if (strncmp(filename, de->d_name, sizeof(filename)) == 0) {
			pathsize = strlen(dir) + strlen(de->d_name) + 2;
			node_pathsize = strlen(dir) + strlen("enabled") + 2;

			path = malloc(pathsize);
			node_path = malloc(node_pathsize);
			if (path == NULL || node_path == NULL) {
				strerror_r(errno, errno_str, sizeof(errno_str));
				ALOGE("Out of memory: %s\n", errno_str);
				free(path);
				free(node_path);
				closedir(d);
				return;
			}

			snprintf(path, pathsize, "%s/%s", dir, filename);
			sysfs_read(path, file_content, sizeof(file_content));
			snprintf(node_path, node_pathsize, "%s/%s", dir, "enabled");

			/*
			 * Some input drivers rely on early suspend and do not
			 * expose a writable enabled sysfs attribute.
			 */
			if (access(node_path, W_OK) == 0) {
				if (strncmp(file_content, "sec_touchkey", 12) == 0 &&
				    !samsung_pwr->touchkey_power_path) {
					ALOGV("%s: found touchkey path: %s\n", __func__, node_path);
					samsung_pwr->touchkey_power_path = strdup(node_path);
				} else if (strncmp(file_content, "sec_touchscreen", 15) == 0 &&
					   !samsung_pwr->touchscreen_power_path) {
					ALOGV("%s: found touchscreen path: %s\n", __func__, node_path);
					samsung_pwr->touchscreen_power_path = strdup(node_path);
				}
			}

			free(path);
			free(node_path);
			path = NULL;
			node_path = NULL;
		}
	}

	closedir(d);
}

/**********************************************************
 *** INIT FUNCTIONS
 **********************************************************/

static void init_cpufreqs(struct samsung_power_module *samsung_pwr)
{
	sysfs_read(SCALING_MIN_FREQ_PATH, samsung_pwr->cpu_min_freq,
		   sizeof(samsung_pwr->cpu_min_freq));
	cpu_interactive_read(HISPEED_FREQ_PATH, samsung_pwr->cpu_hispeed_freq);
	sysfs_read(SCALING_MAX_FREQ_PATH, samsung_pwr->cpu_max_freq,
		   sizeof(samsung_pwr->cpu_max_freq));
	ALOGV("%s: CPU min freq: %s\n", __func__, samsung_pwr->cpu_min_freq);
	ALOGV("%s: CPU hispeed freq: %s\n", __func__, samsung_pwr->cpu_hispeed_freq);
	ALOGV("%s: CPU max freq: %s\n", __func__, samsung_pwr->cpu_max_freq);
}

static void init_touch_input_power_path(struct samsung_power_module *samsung_pwr)
{
	char dir[128];
	uint32_t i;

	for (i = 0; i < 20; i++) {
		snprintf(dir, sizeof(dir), "/sys/class/input/input%u", i);
		find_input_nodes(samsung_pwr, dir);
	}
}

static void samsung_power_init(struct power_module *module)
{
	struct samsung_power_module *samsung_pwr = (struct samsung_power_module *) module;

	get_cpu_interactive_paths();
	init_cpufreqs(samsung_pwr);
	init_touch_input_power_path(samsung_pwr);

	/* Start foreground operation with responsive CPU and GPU floors (SCX35L: 256 MHz). */
	sysfs_write(CPU_NUM_MIN_LIMIT_PATH, "2");
	sysfs_write(GPU_MIN_LIMIT_PATH, "256000");

	/* Tune interactive governor for UI responsiveness on bursty workloads. */
	cpu_interactive_write(TARGET_LOADS_PATH, "80");
	cpu_interactive_write(GO_HISPEED_LOAD_PATH, "85");
	cpu_interactive_write(MIN_SAMPLE_TIME_PATH, "40000");
}

static void samsung_power_set_interactive(struct power_module *module, int on)
{
	struct samsung_power_module *samsung_pwr = (struct samsung_power_module *) module;
	struct stat sb;
	char touchkey_node[2];

	ALOGV("power_set_interactive: %d\n", on);

	sysfs_write(CPU_NUM_MIN_LIMIT_PATH, on ? "2" : "1");
	sysfs_write(GPU_MIN_LIMIT_PATH, on ? "256000" : "-1");

	/* Do not disable input devices if the screen is still on in a non-interactive state. */
	if (!on && read_panel_brightness() > 0) {
		ALOGV("%s: Moving to non-interactive state, but screen is still on,"
		      " not disabling input devices\n", __func__);
		goto out;
	}

	if (samsung_pwr->touchscreen_power_path != NULL)
		sysfs_write(samsung_pwr->touchscreen_power_path, on ? "1" : "0");

	if (samsung_pwr->touchkey_power_path != NULL &&
	    stat(samsung_pwr->touchkey_power_path, &sb) == 0) {
		if (!on) {
			if (sysfs_read(samsung_pwr->touchkey_power_path, touchkey_node,
				       sizeof(touchkey_node)) == 0) {
				if ((touchkey_node[0] - '0') == 0) {
					samsung_pwr->touchkey_blocked = true;
				} else {
					samsung_pwr->touchkey_blocked = false;
					sysfs_write(samsung_pwr->touchkey_power_path, "0");
				}
			}
		} else if (!samsung_pwr->touchkey_blocked) {
			sysfs_write(samsung_pwr->touchkey_power_path, "1");
		}
	}

out:
	cpu_interactive_write(IO_IS_BUSY_PATH, on ? "1" : "0");
	ALOGV("power_set_interactive: %d done\n", on);
}

static void samsung_power_hint(struct power_module *module,
                               power_hint_t hint,
                               void *data)
{
	struct samsung_power_module *samsung_pwr = (struct samsung_power_module *) module;

	switch (hint) {
	case POWER_HINT_INTERACTION:
		if (current_power_profile == PROFILE_POWER_SAVE)
			return;

		ALOGV("%s: POWER_HINT_INTERACTION", __func__);
		send_boostpulse(samsung_pwr);
		break;

	case POWER_HINT_VSYNC:
		ALOGV("%s: POWER_HINT_VSYNC", __func__);
		break;

	case POWER_HINT_SET_PROFILE: {
		int profile = *((intptr_t *)data);

		ALOGV("%s: POWER_HINT_SET_PROFILE", __func__);
		set_power_profile(samsung_pwr, profile);
		break;
	}

	default:
		break;
	}
}

static int samsung_get_feature(struct power_module *module __unused,
                               feature_t feature)
{
	if (feature == POWER_FEATURE_SUPPORTED_PROFILES)
		return 3;

	return -1;
}

static void samsung_set_feature(struct power_module *module __unused,
                                feature_t feature, int state)
{
	switch (feature) {
#ifdef TARGET_TAP_TO_WAKE_NODE
	case POWER_FEATURE_DOUBLE_TAP_TO_WAKE:
		ALOGV("%s: %s double tap to wake", __func__, state ? "enabling" : "disabling");
		sysfs_write(TARGET_TAP_TO_WAKE_NODE, state > 0 ? "1" : "0");
		break;
#endif
	default:
		(void)state;
		break;
	}
}

static struct hw_module_methods_t power_module_methods = {
	.open = NULL,
};

struct samsung_power_module HAL_MODULE_INFO_SYM = {
	.base = {
		.common = {
			.tag = HARDWARE_MODULE_TAG,
			.module_api_version = POWER_MODULE_API_VERSION_0_2,
			.hal_api_version = HARDWARE_HAL_API_VERSION,
			.id = POWER_HARDWARE_MODULE_ID,
			.name = "Samsung Power HAL",
			.author = "The LineageOS Project",
			.methods = &power_module_methods,
		},

		.init = samsung_power_init,
		.setInteractive = samsung_power_set_interactive,
		.powerHint = samsung_power_hint,
		.getFeature = samsung_get_feature,
		.setFeature = samsung_set_feature
	},

	.lock = PTHREAD_MUTEX_INITIALIZER,
	.boostpulse_fd = -1,
};
