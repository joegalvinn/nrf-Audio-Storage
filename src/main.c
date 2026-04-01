#include <zephyr/kernel.h>
#include <zephyr/fs/fs.h>
#include <zephyr/fs/littlefs.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/logging/log.h>
#include <bluetooth/services/nus.h>
#include <string.h>
#include <stdio.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/storage/flash_map.h>

#define STORAGE_PARTITION_ID FIXED_PARTITION_ID(littlefs_storage)

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL,
				  0x9E, 0xCA, 0xDC, 0x24, 0x0E, 0xE5, 0xA9, 0xE0,
				  0x93, 0xF3, 0xA3, 0xB5, 0x01, 0x00, 0x40, 0x6E),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME,
			sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

LOG_MODULE_REGISTER(audio_storage, LOG_LEVEL_DBG);

/* ── LittleFS mount ─────────────────────────────────────── */
FS_LITTLEFS_DECLARE_DEFAULT_CONFIG(storage);
static struct fs_mount_t lfs_mnt = {
	.type = FS_LITTLEFS,
	.fs_data = &storage,
	.storage_dev = (void *)STORAGE_PARTITION_ID,
	.mnt_point = "/lfs",
};

/* ── Audio transfer state ───────────────────────────────── */
#define MAX_CLIP_SIZE (50 * 1024) /* 50KB max per clip   */
#define CMD_START "START_AUDIO"	  /* begin transfer      */
#define CMD_END "END_AUDIO"		  /* end transfer        */
#define CMD_LIST "LIST"			  /* list stored clips   */
#define CMD_PLAY "PLAY:"		  /* play clip e.g PLAY:1*/
#define CMD_DELETE "DELETE:"	  /* delete clip         */

static uint8_t audio_buf[MAX_CLIP_SIZE];
static uint32_t audio_len = 0;
static bool receiving = false;
static uint8_t clip_index = 0;

static struct bt_conn *current_conn;

/* ── Forward declarations ───────────────────────────────── */
static void send_response(const char *msg);
static void save_audio_clip(void);
static void list_clips(void);
static void play_clip(uint8_t index);
static void delete_clip(uint8_t index);

/* ── Dedicated play thread (avoids BLE stack deadlock) ──── */
static K_THREAD_STACK_DEFINE(play_stack, 2048);
static struct k_thread play_thread_data;
static struct k_sem play_sem;
static uint8_t play_index_req;

static void play_thread_fn(void *p1, void *p2, void *p3)
{
	while (1)
	{
		k_sem_take(&play_sem, K_FOREVER);
		play_clip(play_index_req);
	}
}

/* ── NUS receive callback ───────────────────────────────── */
static void nus_received(struct bt_conn *conn,
						 const uint8_t *data, uint16_t len)
{
	/* Check for text commands first */
	if (len >= strlen(CMD_START) &&
		memcmp(data, CMD_START, strlen(CMD_START)) == 0)
	{
		audio_len = 0;
		receiving = true;
		LOG_INF("Audio transfer started");
		send_response("READY");
		return;
	}

	if (len >= strlen(CMD_END) &&
		memcmp(data, CMD_END, strlen(CMD_END)) == 0)
	{
		receiving = false;
		LOG_INF("Audio transfer complete: %u bytes", audio_len);
		save_audio_clip();
		return;
	}

	if (len >= strlen(CMD_LIST) &&
		memcmp(data, CMD_LIST, strlen(CMD_LIST)) == 0)
	{
		list_clips();
		return;
	}

	if (len >= strlen(CMD_PLAY) &&
		memcmp(data, CMD_PLAY, strlen(CMD_PLAY)) == 0)
	{
		play_index_req = data[strlen(CMD_PLAY)] - '0';
		k_sem_give(&play_sem);
		return;
	}

	if (len >= strlen(CMD_DELETE) &&
		memcmp(data, CMD_DELETE, strlen(CMD_DELETE)) == 0)
	{
		uint8_t idx = data[strlen(CMD_DELETE)] - '0';
		delete_clip(idx);
		return;
	}

	/* Otherwise treat as raw audio data */
	if (receiving)
	{
		if (audio_len + len <= MAX_CLIP_SIZE)
		{
			memcpy(audio_buf + audio_len, data, len);
			audio_len += len;
		}
		else
		{
			LOG_WRN("Audio buffer full!");
			send_response("ERROR:BUFFER_FULL");
			receiving = false;
		}
	}
}

/* ── Save clip to LittleFS ──────────────────────────────── */
static void save_audio_clip(void)
{
	char path[32];
	snprintf(path, sizeof(path), "/lfs/clip_%02d.m4a", clip_index);

	struct fs_file_t file;
	fs_file_t_init(&file);

	int rc = fs_open(&file, path, FS_O_CREATE | FS_O_WRITE);
	if (rc < 0)
	{
		LOG_ERR("Failed to open file: %d", rc);
		send_response("ERROR:FILE_OPEN");
		return;
	}

	rc = fs_write(&file, audio_buf, audio_len);
	fs_close(&file);

	if (rc < 0)
	{
		LOG_ERR("Failed to write: %d", rc);
		send_response("ERROR:FILE_WRITE");
		return;
	}

	LOG_INF("Saved clip %d (%u bytes) to %s", clip_index, audio_len, path);

	char resp[48];
	snprintf(resp, sizeof(resp), "SAVED:clip_%02d:%u", clip_index, audio_len);
	send_response(resp);
	clip_index++;
}

/* ── List clips ─────────────────────────────────────────── */
static void list_clips(void)
{
	struct fs_dir_t dir;
	struct fs_dirent entry;
	fs_dir_t_init(&dir);

	int rc = fs_opendir(&dir, "/lfs");
	if (rc < 0)
	{
		send_response("ERROR:DIR_OPEN");
		return;
	}

	while (fs_readdir(&dir, &entry) == 0 && entry.name[0] != 0)
	{
		char resp[64];
		snprintf(resp, sizeof(resp), "FILE:%s:%zu",
				 entry.name, entry.size);
		send_response(resp);
		k_msleep(10); /* small delay between BLE notifications */
	}

	fs_closedir(&dir);
	send_response("LIST_END");
}

/* ── Send clip back over BLE ────────────────────────────── */
static void play_clip(uint8_t index)
{
	char path[32];
	snprintf(path, sizeof(path), "/lfs/clip_%02d.m4a", index);

	struct fs_file_t file;
	fs_file_t_init(&file);

	int rc = fs_open(&file, path, FS_O_READ);
	if (rc < 0)
	{
		send_response("ERROR:NOT_FOUND");
		return;
	}

	struct fs_dirent info;
	fs_stat(path, &info);

	char resp[32];
	snprintf(resp, sizeof(resp), "PLAYING:%zu", info.size);
	send_response(resp);
	k_msleep(200);

	uint8_t chunk[100];
	ssize_t bytes_read;
	while ((bytes_read = fs_read(&file, chunk, sizeof(chunk))) > 0)
	{
		int retries = 0;
		int err;
		do
		{
			err = bt_nus_send(current_conn, chunk, bytes_read);
			if (err)
			{
				k_msleep(30);
				retries++;
			}
		} while (err && retries < 10);

		if (err)
		{
			LOG_WRN("Dropping chunk after %d retries", retries);
		}
		k_msleep(50);
	}

	fs_close(&file);
	k_msleep(200);
	send_response("PLAY_END");
}

/* ── Delete clip ────────────────────────────────────────── */
static void delete_clip(uint8_t index)
{
	char path[32];
	snprintf(path, sizeof(path), "/lfs/clip_%02d.m4a", index);

	int rc = fs_unlink(path);
	char resp[32];
	if (rc == 0)
	{
		snprintf(resp, sizeof(resp), "DELETED:clip_%02d", index);
	}
	else
	{
		snprintf(resp, sizeof(resp), "ERROR:DELETE:%d", rc);
	}
	send_response(resp);
}

/* ── Send BLE notification ──────────────────────────────── */
static void send_response(const char *msg)
{
	if (current_conn)
	{
		bt_nus_send(current_conn, (const uint8_t *)msg, strlen(msg));
	}
}

/* ── BLE connection callbacks ───────────────────────────── */
static void connected(struct bt_conn *conn, uint8_t err)
{
	if (!err)
	{
		current_conn = bt_conn_ref(conn);
		LOG_INF("Connected");
	}
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	if (current_conn)
	{
		bt_conn_unref(current_conn);
		current_conn = NULL;
	}
	receiving = false;
	LOG_INF("Disconnected (reason %u)", reason);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
};

static struct bt_nus_cb nus_cb = {
	.received = nus_received,
};

/* ── Main ───────────────────────────────────────────────── */
int main(void)
{
	/* Mount LittleFS */
	int rc = fs_mount(&lfs_mnt);
	if (rc < 0)
	{
		LOG_ERR("Failed to mount LittleFS: %d", rc);
		return rc;
	}
	LOG_INF("LittleFS mounted at /lfs");

	/* Init BLE */
	rc = bt_enable(NULL);
	if (rc < 0)
	{
		LOG_ERR("Bluetooth init failed: %d", rc);
		return rc;
	}

	rc = bt_nus_init(&nus_cb);
	if (rc < 0)
	{
		LOG_ERR("NUS init failed: %d", rc);
		return rc;
	}

	/* Init play thread */
	k_sem_init(&play_sem, 0, 1);
	k_thread_create(&play_thread_data, play_stack,
					K_THREAD_STACK_SIZEOF(play_stack),
					play_thread_fn, NULL, NULL, NULL,
					K_PRIO_PREEMPT(10), 0, K_NO_WAIT);

	/* Start advertising */
	int adv_err = bt_le_adv_start(BT_LE_ADV_CONN, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
	if (adv_err)
	{
		LOG_ERR("Advertising failed to start (err %d)", adv_err);
		return adv_err;
	}

	LOG_INF("nRF5340 Audio Storage ready - advertising started");
	return 0;
}