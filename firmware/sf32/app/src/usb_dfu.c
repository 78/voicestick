/**
 * @file usb_dfu.c
 * @brief USB CDC interface for VoiceStick firmware updates
 *
 * SPDX-FileCopyrightText: 2026 SiFli Technologies(Nanjing) Co., Ltd
 * SPDX-License-Identifier: Apache-2.0
 */

#include <rtthread.h>
#include <rtdevice.h>
#include <drivers/pm.h>
#include <board.h>
#include <string.h>

#include "usb_dfu.h"
#include "usb_identity.h"
#include "usb_commands.h"
#include "voice_ble.h"
#include "voice_ota.h"
#include <flashdb.h>
#include "ota_image.h"
#include "board_sensor.h"
#include "board_a0.h"
#include "board_haptic.h"
#include "board_power.h"
#include "bf0_pm.h"
#include "dfu_app.h"

/*============================================================================
 * DFU Trigger Protocol
 *
 * PC tool sends 4-byte magic over USB-CDC to tell user app:
 * "please reboot into DFU mode".
 *
 * Trigger:  0xAA 0x55 0xDF 0x00
 * ACK:      0xAA 0x55 0xDF 0x01  (then reboot)
 *============================================================================*/

#define DFU_TRIGGER_MAGIC_0     0xAA
#define DFU_TRIGGER_MAGIC_1     0x55
#define DFU_TRIGGER_MAGIC_2     0xDF
#define DFU_TRIGGER_CMD_ENTER   0x00
#define DFU_TRIGGER_RSP_ACK     0x01

/*============================================================================
 * CherryUSB CDC ACM
 *============================================================================*/

#include "usbd_core.h"
#include "usbd_cdc_acm.h"

#define CDC_IN_EP   0x85
#define CDC_OUT_EP  0x03
#define CDC_INT_EP  0x86

#define USBD_VID            0x38f4
#define USBD_PID            0x0001
#define USBD_MAX_POWER      100
#define USB_CONFIG_SIZE     (9 + CDC_ACM_DESCRIPTOR_LEN)
#define CDC_MAX_MPS         64

/* --- Descriptors (callback style, matching SDK CherryUSB API) --- */

static const uint8_t device_descriptor[] = {
    USB_DEVICE_DESCRIPTOR_INIT(USB_2_0, 0xEF, 0x02, 0x01,
                               USBD_VID, USBD_PID, 0x0100, 0x01)
};

static const uint8_t config_descriptor[] = {
    USB_CONFIG_DESCRIPTOR_INIT(USB_CONFIG_SIZE, 0x02, 0x01,
                               USB_CONFIG_BUS_POWERED, USBD_MAX_POWER),
    CDC_ACM_DESCRIPTOR_INIT(0x00, CDC_INT_EP, CDC_OUT_EP, CDC_IN_EP,
                            CDC_MAX_MPS, 0x02)
};

static const uint8_t device_quality_descriptor[] = {
    0x0a, USB_DESCRIPTOR_TYPE_DEVICE_QUALIFIER,
    0x00, 0x02, 0x00, 0x00, 0x00, 0x40, 0x00, 0x00
};

static const char *string_descriptors[] = {
    (const char[]){ 0x09, 0x04 },   /* Language */
    "Tenclass",                      /* Manufacturer */
    "VoiceStick",                    /* Product */
    voice_usb_serial,                      /* Serial */
};

static const uint8_t *device_descriptor_callback(uint8_t speed)
{
    (void)speed;
    return device_descriptor;
}

static const uint8_t *config_descriptor_callback(uint8_t speed)
{
    (void)speed;
    return config_descriptor;
}

static const uint8_t *device_quality_descriptor_callback(uint8_t speed)
{
    (void)speed;
    return device_quality_descriptor;
}

static const char *string_descriptor_callback(uint8_t speed, uint8_t index)
{
    (void)speed;
    if (index >= sizeof(string_descriptors) / sizeof(string_descriptors[0]))
        return NULL;
    return string_descriptors[index];
}

static const struct usb_descriptor cdc_descriptor = {
    .device_descriptor_callback         = device_descriptor_callback,
    .config_descriptor_callback         = config_descriptor_callback,
    .device_quality_descriptor_callback = device_quality_descriptor_callback,
    .string_descriptor_callback         = string_descriptor_callback,
};

/* --- State --- */

USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX uint8_t cdc_read_buffer[CDC_MAX_MPS];
USB_NOCACHE_RAM_SECTION USB_MEM_ALIGNX uint8_t cdc_write_buffer[1024];

static volatile bool tx_busy;
static volatile uint32_t verify_length;
static volatile bool haptic_pending;
static uint16_t haptic_req[4];
enum reboot_target { NO_REBOOT, BOOT_APP, BOOT_DFU };
static volatile enum reboot_target ack_pending;
static volatile enum reboot_target reboot_requested;
static const char app_help[] = "{\"mode\":\"app\",\"protocol\":1,\"commands\":{" VS_HELP_COMMON
    "\"RST!\":\"reboot app\",\"DFU!\":\"reboot into loader; both reply OK or BUSY\","
    "\"APP?\":\"VSF1 + base,size,board LE u32\",\"IMG?\":\"append LE u32 length; VSC1 + CRC32,loader support LE u32\","
    "\"BLE?\":\"12 u8: format,ready,owner,pair_window,adv_state,adv_pairing,conn_id(255=none),session,mtu_low,pair_error,disconnect_reason,id_ready\",\"LNK?\":\"VSLP + 5 LE u16: interval(1.25ms),latency,timeout(10ms),profile|attempts<<8,result\","
    "\"SLP?\":\"VSW1 + 13 LE u32: fast,idle,wait_ms,button_flags,timeouts,events,errors,protocol,5 pin IRQ counts\",\"PWR?\":\"VSP1 + 5 LE u32: ticks,sleep_ticks,tick_hz,power_on_mode,wake_source\","
    "\"LED?\":\"VSL1 + RGB LE u32\",\"HAP!\":\"append 4 LE u16: freq_hz,duty_pct,duration_ms,brake_half_cycles\"}}\n";
_Static_assert(sizeof(app_help) <= sizeof(cdc_write_buffer), "HELP reply too long");

static void usb_reply(uint8_t busid, const void *data, size_t len)
{
    memcpy(cdc_write_buffer, data, len);
    tx_busy = true;
    if (usbd_ep_start_write(busid, CDC_IN_EP, cdc_write_buffer, len) < 0)
    {
        tx_busy = false;
        ack_pending = NO_REBOOT;
    }
}

/* --- Endpoint callbacks --- */

void usbd_cdc_acm_bulk_out(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    if (!tx_busy && nbytes == 4)
    {
        if (!memcmp(cdc_read_buffer, "HELP", 4))
            usb_reply(busid, app_help, sizeof(app_help) - 1);
        else if (!memcmp(cdc_read_buffer, "VER?", 4))
            usb_reply(busid, VOICESTICK_VERSION "\n", sizeof(VOICESTICK_VERSION));
        else if (!memcmp(cdc_read_buffer, "PART", 4))
        {
            const struct vs_layout *map = vs_load_layout();
            if (map)
            {
                uint32_t pairs[7][2];
                for (unsigned i = 0; i < 7; i++)
                    memcpy(pairs[i], &map->entries[i].base, 8);
                usb_reply(busid, pairs, sizeof(pairs));
            }
            else if (*(const uint32_t *)VS_LAYOUT_ADDR == UINT32_MAX)
                usb_reply(busid, vs_usb_partitions, sizeof(vs_usb_partitions));
            else
                usb_reply(busid, "NMAP", 4);
        }
        else if (!memcmp(cdc_read_buffer, "RST!", 4) || !memcmp(cdc_read_buffer, "DFU!", 4))
        {
            if (voice_ota_active() || reboot_requested)
                usb_reply(busid, "BUSY", 4);
            else
            {
                ack_pending = cdc_read_buffer[0] == 'R' ? BOOT_APP : BOOT_DFU;
                usb_reply(busid, "OK", 2);
            }
        }
    }
    /* Check for DFU trigger magic: AA 55 DF 00 */
    if (!tx_busy && !voice_ota_active() && nbytes == 4 &&
        cdc_read_buffer[0] == DFU_TRIGGER_MAGIC_0 &&
        cdc_read_buffer[1] == DFU_TRIGGER_MAGIC_1 &&
        cdc_read_buffer[2] == DFU_TRIGGER_MAGIC_2 &&
        cdc_read_buffer[3] == DFU_TRIGGER_CMD_ENTER)
    {
        /* Send ACK */
        cdc_write_buffer[0] = DFU_TRIGGER_MAGIC_0;
        cdc_write_buffer[1] = DFU_TRIGGER_MAGIC_1;
        cdc_write_buffer[2] = DFU_TRIGGER_MAGIC_2;
        cdc_write_buffer[3] = DFU_TRIGGER_RSP_ACK;
        tx_busy = true;
        ack_pending = BOOT_DFU;
        if (usbd_ep_start_write(busid, CDC_IN_EP, cdc_write_buffer, 4) < 0)
            tx_busy = ack_pending = false;
    }

    if (!tx_busy && nbytes == 8 && memcmp(cdc_read_buffer, "IMG?", 4) == 0)
    {
        uint32_t length;
        memcpy(&length, cdc_read_buffer + 4, sizeof(length));
        if (length && length <= HCPU_FLASH_CODE_SIZE)
        {
            tx_busy = true;
            verify_length = length;
            board_signal_work();
        }
    }

    if (!tx_busy && nbytes == 4 && memcmp(cdc_read_buffer, "UID?", 4) == 0)
    {
        voice_usb_identity_reply(cdc_write_buffer, "VSA1");
        tx_busy = true;
        if (usbd_ep_start_write(busid, CDC_IN_EP, cdc_write_buffer, 36) < 0)
            tx_busy = false;
    }
    if (!tx_busy && nbytes == 4 && memcmp(cdc_read_buffer, "APP?", 4) == 0)
    {
        const uint32_t info[] = {HCPU_FLASH_CODE_START_ADDR, HCPU_FLASH_CODE_SIZE,
                                 board_revision()};
        memcpy(cdc_write_buffer, "VSF1", 4);
        memcpy(cdc_write_buffer + 4, info, sizeof(info));
        tx_busy = true;
        if (usbd_ep_start_write(busid, CDC_IN_EP, cdc_write_buffer, 4 + sizeof(info)) < 0)
            tx_busy = false;
    }
    if (!tx_busy && nbytes == 4 && memcmp(cdc_read_buffer, "BLE?", 4) == 0)
    {
        voice_ble_status(cdc_write_buffer);
        tx_busy = true;
        if (usbd_ep_start_write(busid, CDC_IN_EP, cdc_write_buffer, 12) < 0)
            tx_busy = false;
    }
    if (!tx_busy && nbytes == 4 && memcmp(cdc_read_buffer, "LNK?", 4) == 0)
    {
        uint16_t params[5];
        voice_ble_link_parameters(params);
        memcpy(cdc_write_buffer, "VSLP", 4);
        memcpy(cdc_write_buffer + 4, params, sizeof(params));
        tx_busy = true;
        if (usbd_ep_start_write(busid, CDC_IN_EP, cdc_write_buffer, 4 + sizeof(params)) < 0)
            tx_busy = false;
    }
    if (!tx_busy && nbytes == 4 && memcmp(cdc_read_buffer, "SLP?", 4) == 0)
    {
        uint32_t counts[13];
        board_battery_wait_counts(counts);
        memcpy(cdc_write_buffer, "VSW1", 4);
        memcpy(cdc_write_buffer + 4, counts, sizeof(counts));
        tx_busy = true;
        if (usbd_ep_start_write(busid, CDC_IN_EP, cdc_write_buffer, 4 + sizeof(counts)) < 0)
            tx_busy = false;
    }
    if (!tx_busy && nbytes == 4 && memcmp(cdc_read_buffer, "PWR?", 4) == 0)
    {
        const uint32_t stats[] = {rt_tick_get(), board_deep_sleep_ticks(), RT_TICK_PER_SECOND,
                                  SystemPowerOnModeGet(), pm_get_pwron_wakeup_src()};
        memcpy(cdc_write_buffer, "VSP1", 4);
        memcpy(cdc_write_buffer + 4, stats, sizeof(stats));
        tx_busy = true;
        if (usbd_ep_start_write(busid, CDC_IN_EP, cdc_write_buffer, 4 + sizeof(stats)) < 0)
            tx_busy = false;
    }
    if (!tx_busy && nbytes == 4 && memcmp(cdc_read_buffer, "LED?", 4) == 0)
    {
        uint32_t color = board_led_color();
        memcpy(cdc_write_buffer, "VSL1", 4);
        memcpy(cdc_write_buffer + 4, &color, sizeof(color));
        tx_busy = true;
        if (usbd_ep_start_write(busid, CDC_IN_EP, cdc_write_buffer, 8) < 0)
            tx_busy = false;
    }
    if (!tx_busy && nbytes == 12 && memcmp(cdc_read_buffer, "HAP!", 4) == 0)
    {
        if (haptic_pending)
            usb_reply(busid, "BUSY", 4);
        else
        {
            memcpy(haptic_req, cdc_read_buffer + 4, sizeof(haptic_req));
            haptic_pending = true;
            board_signal_work();
            usb_reply(busid, "HOK!", 4);
        }
    }
    /* Re-arm for next reception */
    usbd_ep_start_read(busid, CDC_OUT_EP, cdc_read_buffer, CDC_MAX_MPS);
}

void usbd_cdc_acm_bulk_in(uint8_t busid, uint8_t ep, uint32_t nbytes)
{
    if (nbytes && nbytes % CDC_MAX_MPS == 0 &&
        usbd_ep_start_write(busid, ep, NULL, 0) == 0)
        return;
    tx_busy = false;
    if (ack_pending)
    {
        reboot_requested = ack_pending;
        ack_pending = NO_REBOOT;
        board_signal_work();
    }
}

/* --- CDC control callbacks (required by CherryUSB) --- */

void usbd_cdc_acm_set_dtr(uint8_t busid, uint8_t intf, bool dtr)
{
    (void)busid;
    (void)intf;
    (void)dtr;
}

void usbd_cdc_acm_set_rts(uint8_t busid, uint8_t intf, bool rts)
{
    (void)busid;
    (void)intf;
    (void)rts;
}

void usbd_cdc_acm_set_line_coding(uint8_t busid, uint8_t intf,
                                   struct cdc_line_coding *line_coding)
{
    (void)busid;
    (void)intf;
    (void)line_coding;
}

void usbd_cdc_acm_get_line_coding(uint8_t busid, uint8_t intf,
                                   struct cdc_line_coding *line_coding)
{
    (void)busid;
    (void)intf;
    line_coding->dwDTERate = 115200;
    line_coding->bDataBits = 8;
    line_coding->bParityType = 0;
    line_coding->bCharFormat = 0;
}

/* --- Endpoint and interface structs --- */

static struct usbd_endpoint cdc_out_ep = {
    .ep_addr = CDC_OUT_EP,
    .ep_cb = usbd_cdc_acm_bulk_out,
};

static struct usbd_endpoint cdc_in_ep = {
    .ep_addr = CDC_IN_EP,
    .ep_cb = usbd_cdc_acm_bulk_in,
};

static struct usbd_interface intf0;
static struct usbd_interface intf1;

/* --- Event handler --- */

static void usbd_event_handler(uint8_t busid, uint8_t event)
{
    switch (event)
    {
    case USBD_EVENT_CONFIGURED:
        usbd_ep_start_read(busid, CDC_OUT_EP, cdc_read_buffer, CDC_MAX_MPS);
        break;
    case USBD_EVENT_RESET:
    case USBD_EVENT_DISCONNECTED:
        tx_busy = false;
        ack_pending = false;
        verify_length = 0;
        break;
    default:
        break;
    }
}

/* --- Init --- */

static void usb_dfu_init(void)
{
    voice_usb_init_serial();
    usbd_desc_register(0, &cdc_descriptor);
    usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &intf0));
    usbd_add_interface(0, usbd_cdc_acm_init_intf(0, &intf1));
    usbd_add_endpoint(0, &cdc_out_ep);
    usbd_add_endpoint(0, &cdc_in_ep);
    usbd_initialize(0, USBC_BASE, usbd_event_handler);
}

void usb_dfu_poll(void)
{
    static bool usb_enabled;
    bool powered = board_usb_powered();
    if (powered != usb_enabled)
    {
        if (powered)
        {
            rt_pm_request(PM_SLEEP_MODE_IDLE);
            usb_dfu_init();
        }
        else
        {
            usbd_deinitialize(0);
            tx_busy = ack_pending = false;
            verify_length = 0;
            rt_pm_release(PM_SLEEP_MODE_IDLE);
        }
        usb_enabled = powered;
        board_power_usb_changed();
    }
    uint32_t length = verify_length;
    if (length)
    {
        /* Compute in thread context so a full app check never stalls the USB interrupt. */
        const uint32_t crc = fdb_calc_crc32(0, (const void *)HCPU_FLASH_CODE_START_ADDR, length);
        uint32_t staged_loader = vs_loader_supports_install();
        rt_base_t irq = rt_hw_interrupt_disable();
        if (verify_length == length)
        {
            verify_length = 0;
            memcpy(cdc_write_buffer, "VSC1", 4);
            memcpy(cdc_write_buffer + 4, &crc, 4);
            memcpy(cdc_write_buffer + 8, &staged_loader, 4);
            if (usbd_ep_start_write(0, CDC_IN_EP, cdc_write_buffer, 12) < 0)
                tx_busy = false;
        }
        rt_hw_interrupt_enable(irq);
    }
    if (haptic_pending)
    {
        uint16_t req[4];
        rt_base_t irq = rt_hw_interrupt_disable();
        memcpy(req, haptic_req, sizeof(req));
        haptic_pending = false;
        rt_hw_interrupt_enable(irq);
        board_haptic_trigger(req[0], req[1], req[2], req[3]);
    }
    if (reboot_requested)
    {
        enum reboot_target target = reboot_requested;
        reboot_requested = NO_REBOOT;
        if (target == BOOT_DFU)
            dfu_enter_dfu_mode();
        else
            drv_reboot();
    }
}
