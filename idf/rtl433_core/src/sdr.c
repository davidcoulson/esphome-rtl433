/** @file
    SDR input from RTLSDR or SoapySDR.

    Copyright (C) 2018 Christian Zuckschwerdt
    based on code
    Copyright (C) 2012 by Steve Markgraf <steve@steve-m.de>
    Copyright (C) 2014 by Kyle Keen <keenerd@gmail.com>
    Copyright (C) 2016 by Robert X. Seger

    This program is free software; you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation; either version 2 of the License, or
    (at your option) any later version.
*/

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include "sdr.h"
#include "r_util.h"
#include "abuf.h"
#include "optparse.h"
#include "logger.h"
#include "fatal.h"
#include "compat_pthread.h"
#ifdef ESP_RTL_SDR
#include "esp_rtl_sdr.h"
#include "rtl433_port.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "rtl433_core.h"
#endif
#ifdef RTLSDR
#include <rtl-sdr.h>
#if defined(__linux__) && (defined(__GNUC__) || defined(__clang__))
// not available in rtlsdr 0.5.3, allow weak link for Linux
int __attribute__((weak)) rtlsdr_set_bias_tee(rtlsdr_dev_t *dev, int on);
#endif
#ifdef LIBUSB1
#include <libusb.h> /* libusb_error_name(), libusb_strerror() */
#endif
#endif
#ifdef SOAPYSDR
#include <SoapySDR/Version.h>
#include <SoapySDR/Device.h>
#include <SoapySDR/Formats.h>
#include <SoapySDR/Logger.h>
#if (SOAPY_SDR_API_VERSION < 0x00080000)
#define SoapySDR_free(ptr) free(ptr)
#endif
#endif

#ifndef _MSC_VER
#include <unistd.h>
#endif

#ifdef _WIN32
    #if !defined(_WIN32_WINNT) || (_WIN32_WINNT < 0x0600)
    #undef _WIN32_WINNT
    #define _WIN32_WINNT 0x0600   /* Needed to pull in 'struct sockaddr_storage' */
    #endif

    #include <winsock2.h>
    #include <ws2tcpip.h>
    #define SHUT_RDWR SD_BOTH
    #define perror(str)  ws2_perror(str)

    static void ws2_perror (const char *str)
    {
        if (str && *str)
            fprintf(stderr, "%s: ", str);
        fprintf(stderr, "Winsock error %d.\n", WSAGetLastError());
    }
#else
    #include <sys/types.h>
    #include <sys/socket.h>
    #include <netdb.h>
    #include <netinet/in.h>

    #define SOCKET          int
    #define INVALID_SOCKET  (-1)
    #define closesocket(x)  close(x)
#endif

#define GAIN_STR_MAX_SIZE 64

struct sdr_dev {
    SOCKET rtl_tcp;
    uint32_t rtl_tcp_freq; ///< last known center frequency, rtl_tcp only.
    uint32_t rtl_tcp_rate; ///< last known sample rate, rtl_tcp only.

#ifdef SOAPYSDR
    SoapySDRDevice *soapy_dev;
    SoapySDRStream *soapy_stream;
    double fullScale;
#endif

#ifdef RTLSDR
    rtlsdr_dev_t *rtlsdr_dev;
    sdr_event_cb_t rtlsdr_cb;
    void *rtlsdr_cb_ctx;
#endif

#ifdef ESP_RTL_SDR
    esp_rtl_sdr_handle_t esp_dev; ///< RTL2832U dongle on the ESP32-P4 USB host (esp_rtl_sdr)
    uint32_t esp_freq;            ///< requested center frequency, applied at stream start
    uint32_t esp_rate;            ///< requested sample rate, applied at stream start
    int esp_gain;                 ///< tuner gain in tenths of dB, < 0 = automatic
    int esp_ppm;
    int esp_biastee;              ///< -1 = leave as is
    int esp_digital_agc;          ///< -1 = leave as is
    volatile int esp_streaming;
    uint32_t esp_tune_gen;        ///< bumped (under lock) by every retune or rate change that took effect
#endif

    char *dev_info;

    int running;
    uint8_t *buffer; ///< sdr data buffer current and past frames
    size_t buffer_size; ///< sdr data buffer overall size (num * len)
    size_t buffer_pos; ///< sdr data buffer next write position

    int sample_size;
    int sample_signed;

    uint32_t sample_rate;
    uint32_t center_frequency;

#ifdef THREADS
    pthread_t thread;
    pthread_mutex_t lock; ///< lock for exit_acquire
    int exit_acquire;

    // acquire thread args
    sdr_event_cb_t async_cb;
    void *async_ctx;
    uint32_t buf_num;
    uint32_t buf_len;
#endif
};

/* rtl_tcp helpers */

#pragma pack(push, 1)
struct rtl_tcp_info {
    char magic[4];             // "RTL0"
    uint32_t tuner_number;     // big endian
    uint32_t tuner_gain_count; // big endian
};
#pragma pack(pop)

static int rtltcp_open(sdr_dev_t **out_dev, char const *dev_query, int verbose)
{
    UNUSED(verbose);
    char const *host = "localhost";
    char const *port = "1234";
    char hostport[280]; // 253 chars DNS name plus extra chars

    char const *param = arg_param(dev_query); // strip scheme
    hostport[0] = '\0';
    if (param) {
        snprintf(hostport, sizeof(hostport), "%s", param);
    }
    hostport_param(hostport, &host, &port);

    print_logf(LOG_CRITICAL, "SDR", "rtl_tcp input from %s port %s", host, port);

#ifdef _WIN32
    WSADATA wsa;

    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        perror("WSAStartup()");
        return -1;
    }
#endif

    struct addrinfo hints, *res, *res0;
    int ret;
    SOCKET sock;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family   = PF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = 0;
    hints.ai_flags    = AI_ADDRCONFIG;

    ret = getaddrinfo(host, port, &hints, &res0);
    if (ret) {
        print_log(LOG_ERROR, __func__, gai_strerror(ret));
        return -1;
    }
    sock = INVALID_SOCKET;
    for (res = res0; res; res = res->ai_next) {
        sock = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
        if (sock >= 0) {
            ret = connect(sock, res->ai_addr, (int)res->ai_addrlen);
            if (ret == -1) {
                perror("connect");
                closesocket(sock);
                sock = INVALID_SOCKET;
            }
            else
                break; // success
        }
    }
    freeaddrinfo(res0);
    if (sock == INVALID_SOCKET) {
        perror("socket");
        return -1;
    }

    //int const value_one = 1;
    //ret = setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, (char *)&value_one, sizeof(value_one));
    //if (ret < 0)
    //    fprintf(stderr, "rtl_tcp TCP_NODELAY failed\n");

    struct rtl_tcp_info info;
    ret = recv(sock, (char *)&info, sizeof (info), 0);
    if (ret != 12) {
        print_logf(LOG_ERROR, __func__, "Bad rtl_tcp header (%d)", ret);
        return -1;
    }
    if (strncmp(info.magic, "RTL0", 4)) {
        info.tuner_number = 0; // terminate magic
        print_logf(LOG_ERROR, __func__, "Bad rtl_tcp header magic \"%s\"", info.magic);
        return -1;
    }

    unsigned tuner_number = ntohl(info.tuner_number);
    //int tuner_gain_count  = ntohl(info.tuner_gain_count);

    char const *tuner_names[] = { "Unknown", "E4000", "FC0012", "FC0013", "FC2580", "R820T", "R828D" };
    char const *tuner_name = tuner_number > sizeof (tuner_names) ? "Invalid" : tuner_names[tuner_number];

    print_logf(LOG_CRITICAL, "SDR", "rtl_tcp connected to %s:%s (Tuner: %s)", host, port, tuner_name);

    sdr_dev_t *dev = calloc(1, sizeof(sdr_dev_t));
    if (!dev) {
        WARN_CALLOC("rtltcp_open()");
        return -1; // NOTE: returns error on alloc failure.
    }
#ifdef THREADS
    pthread_mutex_init(&dev->lock, NULL);
#endif

    dev->rtl_tcp = sock;
    dev->sample_size = sizeof(uint8_t) * 2; // CU8
    dev->sample_signed = 0;

    *out_dev = dev;
    return 0;
}

static int rtltcp_close(SOCKET sock)
{
    int ret = shutdown(sock, SHUT_RDWR);
    if (ret == -1) {
        perror("shutdown");
        return -1;
    }

    ret = closesocket(sock);
    if (ret == -1) {
        perror("close");
        return -1;
    }

    return 0;
}

static int rtltcp_read_loop(sdr_dev_t *dev, sdr_event_cb_t cb, void *ctx, uint32_t buf_num, uint32_t buf_len)
{
    size_t buffer_size = (size_t)buf_num * buf_len;
    if (dev->buffer_size != buffer_size) {
        free(dev->buffer);
        dev->buffer = malloc(buffer_size);
        if (!dev->buffer) {
            WARN_MALLOC("rtltcp_read_loop()");
            return -1; // NOTE: returns error on alloc failure.
        }
        dev->buffer_size = buffer_size;
        dev->buffer_pos = 0;
    }

    dev->running = 1;
    do {
        if (dev->buffer_pos + buf_len > buffer_size)
            dev->buffer_pos = 0;
        uint8_t *buffer = &dev->buffer[dev->buffer_pos];
        dev->buffer_pos += buf_len;

        unsigned n_read = 0;
        int r;

        do {
            r = recv(dev->rtl_tcp, &buffer[n_read], buf_len - n_read, MSG_WAITALL);
            if (r <= 0)
                break;
            n_read += r;
            //fprintf(stderr, "readStream ret=%d (of %u)\n", r, n_read);
        } while (n_read < buf_len);
        //fprintf(stderr, "readStream ret=%d (read %u)\n", r, n_read);

        if (r < 0) {
            print_logf(LOG_WARNING, __func__, "sync read failed. %d", r);
        }
        if (n_read == 0) {
            perror("rtl_tcp");
            dev->running = 0;
        }

#ifdef THREADS
        pthread_mutex_lock(&dev->lock);
#endif
        uint32_t sample_rate      = dev->sample_rate;
        uint32_t center_frequency = dev->center_frequency;
#ifdef THREADS
        pthread_mutex_unlock(&dev->lock);
#endif
        sdr_event_t ev = {
                .ev               = SDR_EV_DATA,
                .sample_rate      = sample_rate,
                .center_frequency = center_frequency,
                .buf              = buffer,
                .len              = n_read,
        };
#ifdef THREADS
        pthread_mutex_lock(&dev->lock);
        int exit_acquire = dev->exit_acquire;
        pthread_mutex_unlock(&dev->lock);
        if (exit_acquire) {
            break; // do not deliver any more events
        }
#endif
        if (n_read > 0) // prevent a crash in callback
            cb(&ev, ctx);

    } while (dev->running);

    return 0;
}

#pragma pack(push, 1)
struct command {
    unsigned char cmd;
    unsigned int param;
};
#pragma pack(pop)

// rtl_tcp API
#define RTLTCP_SET_FREQ 0x01
#define RTLTCP_SET_SAMPLE_RATE 0x02
#define RTLTCP_SET_GAIN_MODE 0x03
#define RTLTCP_SET_GAIN 0x04
#define RTLTCP_SET_FREQ_CORRECTION 0x05
#define RTLTCP_SET_IF_TUNER_GAIN 0x06
#define RTLTCP_SET_TEST_MODE 0x07
#define RTLTCP_SET_AGC_MODE 0x08
#define RTLTCP_SET_DIRECT_SAMPLING 0x09
#define RTLTCP_SET_OFFSET_TUNING 0x0a
#define RTLTCP_SET_RTL_XTAL 0x0b
#define RTLTCP_SET_TUNER_XTAL 0x0c
#define RTLTCP_SET_TUNER_GAIN_BY_ID 0x0d
#define RTLTCP_SET_BIAS_TEE 0x0e

static int rtltcp_command(sdr_dev_t *dev, char cmd, int param)
{
    struct command command;
    command.cmd   = cmd;
    command.param = htonl(param);

    return sizeof(command) == send(dev->rtl_tcp, (const char*) &command, sizeof(command), 0) ? 0 : -1;
}

/* RTL-SDR helpers */

#ifdef RTLSDR

static int sdr_open_rtl(sdr_dev_t **out_dev, char const *dev_query, int verbose)
{
    uint32_t device_count = rtlsdr_get_device_count();
    if (!device_count) {
        print_log(LOG_CRITICAL, "SDR", "No supported devices found.");
        return -1;
    }

    if (verbose)
        print_logf(LOG_NOTICE, "SDR", "Found %u device(s)", device_count);

    int dev_index = 0;
    // select rtlsdr device by serial (-d :<serial>)
    if (dev_query && *dev_query == ':') {
        dev_index = rtlsdr_get_index_by_serial(&dev_query[1]);
        if (dev_index < 0) {
            if (verbose)
                print_logf(LOG_ERROR, "SDR", "Could not find device with serial '%s' (err %d)",
                        &dev_query[1], dev_index);
            return -1;
        }
    }

    // select rtlsdr device by number (-d <n>)
    else if (dev_query) {
        dev_index = atoi(dev_query);
        // check if 0 is a parsing error?
        if (dev_index < 0) {
            // select first available rtlsdr device
            dev_index = 0;
            dev_query = NULL;
        }
    }

    char vendor[256] = "n/a", product[256] = "n/a", serial[256] = "n/a";
    int r = -1;
    sdr_dev_t *dev = calloc(1, sizeof(sdr_dev_t));
    if (!dev) {
        WARN_CALLOC("sdr_open_rtl()");
        return -1; // NOTE: returns error on alloc failure.
    }
#ifdef THREADS
    pthread_mutex_init(&dev->lock, NULL);
#endif

    for (uint32_t i = dev_query ? dev_index : 0;
            //cast quiets -Wsign-compare; if dev_index were < 0, would have returned -1 above
            i < (dev_query ? (unsigned)dev_index + 1 : device_count);
            i++) {
        rtlsdr_get_device_usb_strings(i, vendor, product, serial);

        if (verbose)
            print_logf(LOG_NOTICE, "SDR", "trying device %u: %s, %s, SN: %s",
                    i, vendor, product, serial);

        r = rtlsdr_open(&dev->rtlsdr_dev, i);
        if (r < 0) {
            if (verbose)
                print_logf(LOG_ERROR, __func__, "Failed to open rtlsdr device #%u.", i);
        }
        else {
            if (verbose)
                print_logf(LOG_CRITICAL, "SDR", "Using device %u: %s, %s, SN: %s, \"%s\"",
                        i, vendor, product, serial, rtlsdr_get_device_name(i));
            dev->sample_size = sizeof(uint8_t) * 2; // CU8
            dev->sample_signed = 0;

            size_t info_len = 41 + strlen(vendor) + strlen(product) + strlen(serial);
            dev->dev_info = malloc(info_len);
            if (!dev->dev_info)
                FATAL_MALLOC("sdr_open_rtl");
            snprintf(dev->dev_info, info_len, "{\"vendor\":\"%s\", \"product\":\"%s\", \"serial\":\"%s\"}",
                    vendor, product, serial);
            break;
        }
    }
    if (r < 0) {
        free(dev);
        if (verbose)
            print_log(LOG_ERROR, __func__, "Unable to open a device");
    }
    else {
        *out_dev = dev;
    }
    return r;
}

static int rtlsdr_find_tuner_gain(sdr_dev_t *dev, int centigain, int verbose)
{
    /* Get allowed gains */
    int gains_count = rtlsdr_get_tuner_gains(dev->rtlsdr_dev, NULL);
    if (gains_count < 0) {
        if (verbose)
            print_log(LOG_WARNING, __func__, "Unable to get exact gains");
        return centigain;
    }
    if (gains_count < 1) {
        if (verbose)
            print_log(LOG_WARNING, __func__, "No exact gains");
        return centigain;
    }
    if (gains_count > 29) {
        print_log(LOG_ERROR, __func__, "Unexpected gain count, notify maintainers please!");
        return centigain;
    }
    // We known the maximum nunmber of gains is 29.
    // Let's not waste an alloc
    int gains[29] = {0};
    rtlsdr_get_tuner_gains(dev->rtlsdr_dev, gains);

    /* Find allowed gain */
    for (int i = 0; i < gains_count; ++i) {
        if (centigain <= gains[i]) {
            centigain = gains[i];
            break;
        }
    }
    if (centigain > gains[gains_count - 1]) {
        centigain = gains[gains_count - 1];
    }

    return centigain;
}

static void rtlsdr_read_cb(unsigned char *iq_buf, uint32_t len, void *ctx)
{
    sdr_dev_t *dev = ctx;

    //fprintf(stderr, "rtlsdr_read_cb enter...\n");
#ifdef THREADS
    pthread_mutex_lock(&dev->lock);
    int exit_acquire = dev->exit_acquire;
    pthread_mutex_unlock(&dev->lock);
    if (exit_acquire) {
        // we get one more call after rtlsdr_cancel_async(),
        // it then takes a full second until rtlsdr_read_async() ends.
        //fprintf(stderr, "rtlsdr_read_cb stopping...\n");
        return; // do not deliver any more events
    }
#endif

    if (dev->buffer_pos + len > dev->buffer_size)
        dev->buffer_pos = 0;
    uint8_t *buffer = &dev->buffer[dev->buffer_pos];
    dev->buffer_pos += len;

    // NOTE: we need to copy the buffer, it might go away on cancel_async
    memcpy(buffer, iq_buf, len);

#ifdef THREADS
    pthread_mutex_lock(&dev->lock);
#endif
    uint32_t sample_rate      = dev->sample_rate;
    uint32_t center_frequency = dev->center_frequency;
#ifdef THREADS
    pthread_mutex_unlock(&dev->lock);
#endif
    sdr_event_t ev = {
            .ev               = SDR_EV_DATA,
            .sample_rate      = sample_rate,
            .center_frequency = center_frequency,
            .buf              = buffer,
            .len              = len,
    };
    //fprintf(stderr, "rtlsdr_read_cb cb...\n");
    if (len > 0) // prevent a crash in callback
        dev->rtlsdr_cb(&ev, dev->rtlsdr_cb_ctx);
    //fprintf(stderr, "rtlsdr_read_cb cb done.\n");
    // NOTE: we actually need to copy the buffer to prevent it going away on cancel_async
}

static int rtlsdr_read_loop(sdr_dev_t *dev, sdr_event_cb_t cb, void *ctx, uint32_t buf_num, uint32_t buf_len)
{
    size_t buffer_size = (size_t)buf_num * buf_len;
    if (dev->buffer_size != buffer_size) {
        free(dev->buffer);
        dev->buffer = malloc(buffer_size);
        if (!dev->buffer) {
            WARN_MALLOC("rtlsdr_read_loop()");
            return -1; // NOTE: returns error on alloc failure.
        }
        dev->buffer_size = buffer_size;
        dev->buffer_pos = 0;
    }

    int r = 0;

    dev->rtlsdr_cb = cb;
    dev->rtlsdr_cb_ctx = ctx;

    dev->running = 1;

        r = rtlsdr_read_async(dev->rtlsdr_dev, rtlsdr_read_cb, dev, buf_num, buf_len);
        // rtlsdr_read_async() returns possible error codes from:
        //     if (!dev) return -1;
        //     if (RTLSDR_INACTIVE != dev->async_status) return -2;
        //     r = libusb_submit_transfer(dev->xfer[i]);
        //     r = libusb_handle_events_timeout_completed(dev->ctx, &tv,
        //     r = libusb_cancel_transfer(dev->xfer[i]);
        // We can safely assume it's an libusb error.
        if (r < 0) {
#ifdef LIBUSB1
            print_logf(LOG_ERROR, __func__, "%s: %s! "
                            "Check your RTL-SDR dongle, USB cables, and power supply.",
                    libusb_error_name(r), libusb_strerror(r));
#else
            print_logf(LOG_ERROR, __func__, "LIBUSB_ERROR: %d! "
                            "Check your RTL-SDR dongle, USB cables, and power supply.",
                    r);
#endif
            dev->running = 0;
        }
    print_log(LOG_DEBUG, __func__, "rtlsdr_read_async done");

    return r;
}

#endif

/* SoapySDR helpers */

#ifdef SOAPYSDR

static int soapysdr_set_bandwidth(SoapySDRDevice *dev, uint32_t bandwidth)
{
    int r;
    r = (int)SoapySDRDevice_setBandwidth(dev, SOAPY_SDR_RX, 0, (double)bandwidth);
    uint32_t applied_bw = 0;
    if (r != 0) {
        print_log(LOG_WARNING, "SDR", "Failed to set bandwidth.");
    }
    else if (bandwidth > 0) {
        applied_bw = (uint32_t)SoapySDRDevice_getBandwidth(dev, SOAPY_SDR_RX, 0);
        if (applied_bw)
            print_logf(LOG_NOTICE, "SDR", "Bandwidth parameter %u Hz resulted in %u Hz.", bandwidth, applied_bw);
        else
            print_logf(LOG_NOTICE, "SDR", "Set bandwidth parameter %u Hz.", bandwidth);
    }
    else {
        print_logf(LOG_NOTICE, "SDR", "Bandwidth set to automatic resulted in %u Hz.", applied_bw);
    }
    return r;
}

static int soapysdr_direct_sampling(SoapySDRDevice *dev, int on)
{
    int r = 0;
    char const *value;
    if (on == 0)
        value = "0";
    else if (on == 1)
        value = "1";
    else if (on == 2)
        value = "2";
    else
        return -1;
    SoapySDRDevice_writeSetting(dev, "direct_samp", value);
    char *set_value = SoapySDRDevice_readSetting(dev, "direct_samp");

    if (set_value == NULL) {
        print_log(LOG_ERROR, __func__, "Failed to set direct sampling moden");
        return r;
    }
    int set_num = atoi(set_value);
    if (set_num == 0) {
        print_log(LOG_CRITICAL, "SDR", "Direct sampling mode disabled.");}
    else if (set_num == 1) {
        print_log(LOG_CRITICAL, "SDR", "Enabled direct sampling mode, input 1/I.");}
    else if (set_num == 2) {
        print_log(LOG_CRITICAL, "SDR", "Enabled direct sampling mode, input 2/Q.");}
    else if (set_num == 3) {
        print_log(LOG_CRITICAL, "SDR", "Enabled no-mod direct sampling mode.");}
    SoapySDR_free(set_value);
    return r;
}

static int soapysdr_offset_tuning(SoapySDRDevice *dev)
{
    int r = 0;
    SoapySDRDevice_writeSetting(dev, "offset_tune", "true");
    char *set_value = SoapySDRDevice_readSetting(dev, "offset_tune");

    if (strcmp(set_value, "true") != 0) {
        /* TODO: detection of failure modes
        if (r == -2)
            print_log(LOG_WARNING, __func__, "Failed to set offset tuning: tuner doesn't support offset tuning!");
        else if (r == -3)
            print_log(LOG_WARNING, __func__, "Failed to set offset tuning: direct sampling not combinable with offset tuning!");
        else
        */
            print_log(LOG_WARNING, __func__, "Failed to set offset tuning.");
    }
    else {
        print_log(LOG_CRITICAL, "SDR", "Offset tuning mode enabled.");
    }
    SoapySDR_free(set_value);
    return r;
}

static int soapysdr_auto_gain(SoapySDRDevice *dev, int verbose)
{
    int r = 0;

    r = SoapySDRDevice_hasGainMode(dev, SOAPY_SDR_RX, 0);
    if (r) {
        r = SoapySDRDevice_setGainMode(dev, SOAPY_SDR_RX, 0, 1);
        if (r != 0) {
            print_log(LOG_WARNING, __func__, "Failed to enable automatic gain.");
        }
        else {
            if (verbose)
                print_log(LOG_CRITICAL, "SDR", "Tuner set to automatic gain.");
        }
    }

    // Per-driver hacks TODO: clean this up
    char *driver = SoapySDRDevice_getDriverKey(dev);
    if (strcmp(driver, "HackRF") == 0) {
        // HackRF has three gains LNA, VGA, and AMP, setting total distributes amongst, 116.0 dB seems to work well,
        // even though it logs HACKRF_ERROR_INVALID_PARAM? https://github.com/rxseger/rx_tools/issues/9
        // Total gain is distributed amongst all gains, 116 = 37,65,1; the LNA is OK (<40) but VGA is out of range (65 > 62)
        // TODO: generic means to set all gains, of any SDR? string parsing LNA=#,VGA=#,AMP=#?
        r = SoapySDRDevice_setGainElement(dev, SOAPY_SDR_RX, 0, "LNA", 40.); // max 40
        if (r != 0) {
            print_log(LOG_WARNING, __func__, "Failed to set LNA tuner gain.");
        }
        r = SoapySDRDevice_setGainElement(dev, SOAPY_SDR_RX, 0, "VGA", 20.); // max 65
        if (r != 0) {
            print_log(LOG_WARNING, __func__, "Failed to set VGA tuner gain.");
        }
        r = SoapySDRDevice_setGainElement(dev, SOAPY_SDR_RX, 0, "AMP", 0.); // on or off
        if (r != 0) {
            print_log(LOG_WARNING, __func__, "Failed to set AMP tuner gain.");
        }

    }
    SoapySDR_free(driver);
    // otherwise leave unset, hopefully the driver has good defaults

    return r;
}

static int soapysdr_gain_str_set(SoapySDRDevice *dev, char const *gain_str, int verbose)
{
    if (!gain_str || !*gain_str || strlen(gain_str) >= GAIN_STR_MAX_SIZE)
        return -1;

    int r = 0;

    // Disable automatic gain
    r = SoapySDRDevice_hasGainMode(dev, SOAPY_SDR_RX, 0);
    if (r) {
        r = SoapySDRDevice_setGainMode(dev, SOAPY_SDR_RX, 0, 0);
        if (r != 0) {
            print_log(LOG_WARNING, __func__, "Failed to disable automatic gain.");
        }
        else {
            if (verbose)
                print_log(LOG_NOTICE, "SDR", "Tuner set to manual gain.");
        }
    }

    if (strchr(gain_str, '=')) {
        char gain_cpy[GAIN_STR_MAX_SIZE];
        snprintf(gain_cpy, sizeof(gain_cpy), "%s", gain_str);
        char *gain_p = gain_cpy;
        // Set each gain individually (more control)
        char *name;
        char *value;
        while (getkwargs(&gain_p, &name, &value)) {
            double num = atof(value);
            if (verbose)
                print_logf(LOG_NOTICE, "SDR", "Setting gain element %s: %f dB", name, num);
            r = SoapySDRDevice_setGainElement(dev, SOAPY_SDR_RX, 0, name, num);
            if (r != 0) {
                print_logf(LOG_WARNING, __func__, "setGainElement(%s, %f) failed: %d", name, num, r);
            }
        }
    }
    else {
        // Set overall gain and let SoapySDR distribute amongst components
        double value = atof(gain_str);
        r = SoapySDRDevice_setGain(dev, SOAPY_SDR_RX, 0, value);
        if (r != 0) {
            print_log(LOG_WARNING, __func__, "Failed to set tuner gain.");
        }
        else {
            if (verbose)
                print_logf(LOG_NOTICE, __func__, "Tuner gain set to %0.2f dB.", value);
        }
        // read back and print each individual gain element
        if (verbose) {
            size_t len = 0;
            char **gains = SoapySDRDevice_listGains(dev, SOAPY_SDR_RX, 0, &len);
            fprintf(stderr, "Gain elements: ");
            for (size_t i = 0; i < len; ++i) {
                double gain = SoapySDRDevice_getGain(dev, SOAPY_SDR_RX, 0);
                fprintf(stderr, "%s=%g ", gains[i], gain);
            }
            fprintf(stderr, "\n");
            SoapySDRStrings_clear(&gains, len);
        }
    }

    return r;
}

static void soapysdr_show_device_info(SoapySDRDevice *dev)
{
    size_t len = 0, i = 0;
    char *hwkey;
    SoapySDRKwargs args;
    char **antennas;
    char **gains;
    char **frequencies;
    SoapySDRRange *frequencyRanges;
    SoapySDRRange *rates;
    SoapySDRRange *bandwidths;
    double fullScale;
    char **stream_formats;
    char *native_stream_format;

    int direction = SOAPY_SDR_RX;
    size_t channel = 0;

    // buffer sized for one line of log output
    char message[256];
    abuf_t msg = {0};

    abuf_init(&msg, message, sizeof(message));
    hwkey = SoapySDRDevice_getHardwareKey(dev);
    abuf_printf(&msg, "Using device %s: ", hwkey);
    SoapySDR_free(hwkey);

    args = SoapySDRDevice_getHardwareInfo(dev);
    for (i = 0; i < args.size; ++i) {
        abuf_printf(&msg, "%s=%s ", args.keys[i], args.vals[i]);
    }
    SoapySDRKwargs_clear(&args);
    print_log(LOG_NOTICE, "SoapySDR", message);

    abuf_init(&msg, message, sizeof(message));
    antennas = SoapySDRDevice_listAntennas(dev, direction, channel, &len);
    abuf_printf(&msg, "Found %zu antenna(s): ", len);
    for (i = 0; i < len; ++i) {
        abuf_printf(&msg, "%s ", antennas[i]);
    }
    SoapySDRStrings_clear(&antennas, len);
    print_log(LOG_NOTICE, "SoapySDR", message);

    abuf_init(&msg, message, sizeof(message));
    gains = SoapySDRDevice_listGains(dev, direction, channel, &len);
    abuf_printf(&msg, "Found %zu gain(s): ", len);
    for (i = 0; i < len; ++i) {
        SoapySDRRange gainRange = SoapySDRDevice_getGainRange(dev, direction, channel);
        abuf_printf(&msg, "%s %.0f - %.0f (step %.0f) ", gains[i], gainRange.minimum, gainRange.maximum, gainRange.step);
    }
    SoapySDRStrings_clear(&gains, len);
    print_log(LOG_NOTICE, "SoapySDR", message);

    abuf_init(&msg, message, sizeof(message));
    frequencies = SoapySDRDevice_listFrequencies(dev, direction, channel, &len);
    abuf_printf(&msg, "Found %zu frequencies: ", len);
    for (i = 0; i < len; ++i) {
        abuf_printf(&msg, "%s ", frequencies[i]);
    }
    SoapySDRStrings_clear(&frequencies, len);
    print_log(LOG_NOTICE, "SoapySDR", message);

    abuf_init(&msg, message, sizeof(message));
    frequencyRanges = SoapySDRDevice_getFrequencyRange(dev, direction, channel, &len);
    abuf_printf(&msg, "Found %zu frequency range(s): ", len);
    for (i = 0; i < len; ++i) {
        abuf_printf(&msg, "%.0f - %.0f (step %.0f) ", frequencyRanges[i].minimum, frequencyRanges[i].maximum, frequencyRanges[i].step);
    }
    SoapySDR_free(frequencyRanges);
    print_log(LOG_NOTICE, "SoapySDR", message);

    abuf_init(&msg, message, sizeof(message));
    rates = SoapySDRDevice_getSampleRateRange(dev, direction, channel, &len);
    abuf_printf(&msg, "Found %zu sample rate range(s): ", len);
    for (i = 0; i < len; ++i) {
        if (rates[i].minimum == rates[i].maximum)
            abuf_printf(&msg, "%.0f ", rates[i].minimum);
        else
            abuf_printf(&msg, "%.0f - %.0f (step %.0f) ", rates[i].minimum, rates[i].maximum, rates[i].step);
    }
    SoapySDR_free(rates);
    print_log(LOG_NOTICE, "SoapySDR", message);

    abuf_init(&msg, message, sizeof(message));
    bandwidths = SoapySDRDevice_getBandwidthRange(dev, direction, channel, &len);
    abuf_printf(&msg, "Found %zu bandwidth range(s): ", len);
    for (i = 0; i < len; ++i) {
        abuf_printf(&msg, "%.0f - %.0f (step %.0f) ", bandwidths[i].minimum, bandwidths[i].maximum, bandwidths[i].step);
    }
    SoapySDR_free(bandwidths);
    print_log(LOG_NOTICE, "SoapySDR", message);

    double bandwidth = SoapySDRDevice_getBandwidth(dev, direction, channel);
    print_logf(LOG_NOTICE, "SoapySDR", "Found current bandwidth: %.0f", bandwidth);

    abuf_init(&msg, message, sizeof(message));
    stream_formats = SoapySDRDevice_getStreamFormats(dev, direction, channel, &len);
    abuf_printf(&msg, "Found %zu stream format(s): ", len);
    for (i = 0; i < len; ++i) {
        abuf_printf(&msg, "%s ", stream_formats[i]);
    }
    SoapySDRStrings_clear(&stream_formats, len);
    print_log(LOG_NOTICE, "SoapySDR", message);

    native_stream_format = SoapySDRDevice_getNativeStreamFormat(dev, direction, channel, &fullScale);
    print_logf(LOG_NOTICE, "SoapySDR", "Found native stream format: %s (full scale: %.1f)", native_stream_format, fullScale);
    SoapySDR_free(native_stream_format);
}

static int sdr_open_soapy(sdr_dev_t **out_dev, char const *dev_query, int verbose)
{
    if (verbose) {
        SoapySDR_setLogLevel(SOAPY_SDR_DEBUG);
    }

    sdr_dev_t *dev = calloc(1, sizeof(sdr_dev_t));
    if (!dev) {
        WARN_CALLOC("sdr_open_soapy()");
        return -1; // NOTE: returns error on alloc failure.
    }
#ifdef THREADS
    pthread_mutex_init(&dev->lock, NULL);
#endif

    dev->soapy_dev = SoapySDRDevice_makeStrArgs(dev_query);
    if (!dev->soapy_dev) {
        if (verbose)
            print_logf(LOG_ERROR, __func__, "Failed to open sdr device matching '%s'.", dev_query);
        free(dev);
        return -1;
    }

    if (verbose) {
        soapysdr_show_device_info(dev->soapy_dev);
    }

    // Check supported formats
    int supports_cs16 = 0;
    int supports_cf32 = 0;
    size_t len = 0;
    char **stream_formats = SoapySDRDevice_getStreamFormats(dev->soapy_dev, SOAPY_SDR_RX, 0, &len);
    for (size_t i = 0; i < len; ++i) {
        if (!strcmp(SOAPY_SDR_CS16, stream_formats[i])) {
            supports_cs16 = 1;
        }
        if (!strcmp(SOAPY_SDR_CF32, stream_formats[i])) {
            supports_cf32 = 1;
        }
    }
    SoapySDRStrings_clear(&stream_formats, len);

    // select a stream format, in preference order: native CU8, CS8, CS16, forced CS16
    // stream_formats = SoapySDRDevice_getStreamFormats(dev->soapy_dev, SOAPY_SDR_RX, 0, &len);
    char *native_format = SoapySDRDevice_getNativeStreamFormat(dev->soapy_dev, SOAPY_SDR_RX, 0, &dev->fullScale);
    int native_cu8 = !strcmp(SOAPY_SDR_CU8, native_format);
    // int native_cs8 = !strcmp(SOAPY_SDR_CS8, native_format);
    int native_cs16 = !strcmp(SOAPY_SDR_CS16, native_format);
    SoapySDR_free(native_format);

    char const *selected_format;
    if (native_cu8) {
        // actually not supported by SoapySDR
        selected_format = SOAPY_SDR_CU8;
        dev->sample_size = sizeof(uint8_t) * 2; // CU8
        dev->sample_signed = 0;
    }
//    else if (native_cs8) {
//        // TODO: CS8 needs conversion to CU8
//        // e.g. RTL-SDR (8 bit), scale is 128.0
//        selected_format = SOAPY_SDR_CS8;
//        dev->sample_size = sizeof(int8_t) * 2; // CS8
//        dev->sample_signed = 1;
//    }
    else if (native_cs16) {
        // e.g. LimeSDR-mini (12 bit), native scale is 2048.0
        // e.g. SDRplay RSP1A (14 bit), native scale is 32767.0
        selected_format = SOAPY_SDR_CS16;
        dev->sample_size = sizeof(int16_t) * 2; // CS16
        dev->sample_signed = 1;
    }
    else if (supports_cs16) {
        // force CS16
        selected_format = SOAPY_SDR_CS16;
        dev->sample_size = sizeof(int16_t) * 2; // CS16
        dev->sample_signed = 1;
        dev->fullScale = 32768.0; // assume max for SOAPY_SDR_CS16
    }
    else if (supports_cf32) {
        // native CF32 or forced CF32, e.g. RedPitaya
        selected_format    = SOAPY_SDR_CF32;
        dev->sample_size   = sizeof(float) * 2; // CF32
        dev->sample_signed = 1;
        dev->fullScale     = 1.0;
    }
    else {
        // No supported sample formats, log and abort
        print_log(LOG_ERROR, __func__, "No supported sample formats for sdr device");
        free(dev);
        return -3;
    }
    print_logf(LOG_NOTICE, "SoapySDR", "Using stream format: %s (scale %.1f)", selected_format, dev->fullScale);

    SoapySDRKwargs args = SoapySDRDevice_getHardwareInfo(dev->soapy_dev);
    size_t info_len     = 2;
    for (size_t i = 0; i < args.size; ++i) {
        info_len += strlen(args.keys[i]) + strlen(args.vals[i]) + 6;
    }
    char *p = dev->dev_info = malloc(info_len);
    if (!dev->dev_info) {
        FATAL_MALLOC("sdr_open_soapy");
    }
    for (size_t i = 0; i < args.size; ++i) {
        p += sprintf(p, "%s\"%s\":\"%s\"", i ? "," : "{", args.keys[i], args.vals[i]);
    }
    sprintf(p, "}");
    SoapySDRKwargs_clear(&args);

    SoapySDRKwargs stream_args = {0};
    int r;
#if SOAPY_SDR_API_VERSION >= 0x00080000
    // API version 0.8
#undef SoapySDRDevice_setupStream
    dev->soapy_stream = SoapySDRDevice_setupStream(dev->soapy_dev, SOAPY_SDR_RX, selected_format, NULL, 0, &stream_args);
    r = dev->soapy_stream == NULL;
#else
    // API version 0.7
    r = SoapySDRDevice_setupStream(dev->soapy_dev, &dev->soapy_stream, SOAPY_SDR_RX, selected_format, NULL, 0, &stream_args);
#endif
    if (r != 0) {
        if (verbose) {
            print_log(LOG_ERROR, __func__, "Failed to setup sdr device");
        }
        free(dev->dev_info);
        free(dev);
        return -3;
    }

    *out_dev = dev;
    return 0;
}

// the buffer sizes can't be proven to be correct
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wpragmas"
#pragma GCC diagnostic ignored "-Wunknown-warning-option"
#pragma GCC diagnostic ignored "-Wanalyzer-allocation-size"

static int soapysdr_read_loop(sdr_dev_t *dev, sdr_event_cb_t cb, void *ctx, uint32_t buf_num, uint32_t buf_len)
{
    size_t buffer_size = (size_t)buf_num * buf_len;
    if (dev->buffer_size != buffer_size) {
        free(dev->buffer);
        dev->buffer = malloc(buffer_size);
        if (!dev->buffer) {
            WARN_MALLOC("soapysdr_read_loop()");
            return -1; // NOTE: returns error on alloc failure.
        }
        dev->buffer_size = buffer_size;
        dev->buffer_pos = 0;
    }

    size_t buf_elems = buf_len / dev->sample_size;

    dev->running = 1;
    do {
        if (dev->buffer_pos + buf_len > buffer_size)
            dev->buffer_pos = 0;
        int16_t *buffer = (void *)&dev->buffer[dev->buffer_pos];
        dev->buffer_pos += buf_len;

        void *buffs[]    = {buffer};
        int flags        = 0;
        long long timeNs = 0;
        long timeoutUs   = 1000000; // 1 second
        unsigned n_read  = 0, i;
        int r;

        do {
            buffs[0] = &buffer[n_read * 2];
            r  = SoapySDRDevice_readStream(dev->soapy_dev, dev->soapy_stream, buffs, buf_elems - n_read, &flags, &timeNs, timeoutUs);
            if (r < 0)
                break;
            n_read += r; // r is number of elements read, elements=complex pairs, so buffer length is twice
            //fprintf(stderr, "readStream ret=%d, flags=%d, timeNs=%lld (%zu - %u)\n", r, flags, timeNs, buf_elems, n_read);
        } while (n_read < buf_elems);
        //fprintf(stderr, "readStream ret=%u (%u), flags=%d, timeNs=%lld\n", n_read, buf_len, flags, timeNs);
        if (r < 0) {
            if (r == SOAPY_SDR_OVERFLOW) {
                fprintf(stderr, "O");
                fflush(stderr);
                continue;
            }
            print_logf(LOG_WARNING, __func__, "sync read failed. %d", r);
        }

        int output_sample_size = dev->sample_size; // default is to copy samples as-is
        // convert to CS16 or CU8 if needed
        // if converting CS8 to CU8 -- vectorized with -O3
        //for (i = 0; i < n_read * 2; ++i)
        //    cu8buf[i] = (int8_t)cu8buf[i] + 128;
        if (dev->sample_size == sizeof(float) * 2) {
            // Convert CF32 buffer to CS16 buffer
            float const *cf32_buffer = (void *)buffer;

            // clamp float to [-1,1] and scale to Q0.15
            for (i = 0; i < n_read * 2; ++i) {
                int s_tmp = cf32_buffer[i] * INT16_MAX;
                if (s_tmp < -INT16_MAX) {
                    s_tmp = -INT16_MAX;
                }
                else if (s_tmp > INT16_MAX) {
                    s_tmp = INT16_MAX;
                }
                buffer[i] = s_tmp;
            }

            output_sample_size = sizeof(int16_t) * 2; // CS16
        }

        // TODO: SoapyRemote doesn't scale properly when reading (local) CS16 from (remote) CS8
        // rescale cs16 buffer
        if (dev->fullScale >= 2047.0 && dev->fullScale <= 2048.0) {
            for (i = 0; i < n_read * 2; ++i)
                buffer[i] *= 16; // prevent left shift of negative value
        }
        else if (dev->fullScale > 1.0 && dev->fullScale < 32767.0) {
            int upscale = 32768 / dev->fullScale;
            for (i = 0; i < n_read * 2; ++i)
                buffer[i] *= upscale;
        }

#ifdef THREADS
        pthread_mutex_lock(&dev->lock);
#endif
        uint32_t sample_rate      = dev->sample_rate;
        uint32_t center_frequency = dev->center_frequency;
#ifdef THREADS
        pthread_mutex_unlock(&dev->lock);
#endif
        sdr_event_t ev = {
                .ev               = SDR_EV_DATA,
                .sample_rate      = sample_rate,
                .center_frequency = center_frequency,
                .buf              = buffer,
                .len              = n_read * output_sample_size,
        };
#ifdef THREADS
        pthread_mutex_lock(&dev->lock);
        int exit_acquire = dev->exit_acquire;
        pthread_mutex_unlock(&dev->lock);
        if (exit_acquire) {
            break; // do not deliver any more events
        }
#endif
        if (n_read > 0) // prevent a crash in callback
            cb(&ev, ctx);

    } while (dev->running);

    return 0;
}

#pragma GCC diagnostic pop

#endif

/* esp_rtl_sdr (ESP32-P4 USB host) */

#ifdef ESP_RTL_SDR

#define ESP_SDR_DEFAULT_FREQ 433920000u
#define ESP_SDR_DEFAULT_RATE 250000u
#define ESP_SDR_ATTACH_WAIT_MS 15000
#define ESP_SDR_READ_TIMEOUT_MS 500
#define ESP_SDR_NOT_STREAMING_MAX_MS 5000 // longer than the stop/start a rate change does
#define ESP_SDR_START_BACKOFF_MAX_MS 30000

// The open handle, for the ESPHome component's diagnostics; guarded against a concurrent close
static pthread_mutex_t esp_active_lock = PTHREAD_MUTEX_INITIALIZER;
static esp_rtl_sdr_handle_t esp_active = NULL;
// The driver (and the USB host library under it) is installed once and kept: uninstalling with a device
// attached fails in the host library, and a re-install after that fails too. A restart or replug only
// stops and starts the stream; the driver's own rescan handles the dongle coming back.
static esp_rtl_sdr_handle_t esp_handle = NULL;

int rtl433_port_usb_stats(struct rtl433_usb_stats *out)
{
    int ok = 0;
    pthread_mutex_lock(&esp_active_lock);
    if (esp_active) {
        esp_rtl_sdr_metrics_t m;
        if (esp_rtl_sdr_get_metrics(esp_active, &m) == ESP_OK) {
            out->effective_sps  = m.effective_sps;
            out->sample_rate    = m.sample_rate_sps;
            out->frequency      = m.frequency_hz;
            out->overruns       = m.overruns;
            out->consumer_drops = m.consumer_drops;
            out->bytes_total    = m.bytes_total;
            ok = 1;
        }
    }
    pthread_mutex_unlock(&esp_active_lock);
    return ok;
}

// Counts the driver's disconnect events. The callback runs on the driver's USB task, which must not touch an
// sdr_dev_t: the main task can close (free) it at any moment. The read loop compares this instead.
static volatile uint32_t esp_disconnects = 0;
// Counts the driver's EVT_ERROR events, for the same reason. The driver sends one when the stream dies
// (FAULT), when an unplugged dongle cannot be closed yet, or when a retune failed and it kept the previous
// frequency (the samples are then not where rtl_433 decodes). The read loop restarts the input on a change.
static volatile uint32_t esp_errors = 0;

static void esp_sdr_event_cb(esp_rtl_sdr_event_t event, const void *payload, void *ctx)
{
    UNUSED(ctx);
    switch (event) {
    case ESP_RTL_SDR_EVT_ENUMERATED: {
        esp_rtl_sdr_device_info_t const *info = payload;
        if (info)
            print_logf(LOG_NOTICE, "SDR", "USB SDR attached: %s %s, SN: %s (%s speed)",
                    info->manufacturer, info->product, info->serial, info->high_speed ? "high" : "full");
        break;
    }
    case ESP_RTL_SDR_EVT_DISCONNECTED:
        esp_disconnects++; // first: the log below may block
        print_log(LOG_ERROR, "SDR", "USB SDR disconnected");
        break;
    case ESP_RTL_SDR_EVT_ERROR: {
        esp_errors++; // first: the log below may block
        esp_rtl_sdr_error_info_t const *err = payload;
        if (err)
            print_logf(LOG_WARNING, "SDR", "esp_rtl_sdr: %s %s", esp_rtl_sdr_err_to_name(err->code), err->message);
        break;
    }
    default:
        break;
    }
}

static int esp_opened_before = 0; // only the first open (start-up) waits for the dongle
static int esp_absent_logged = 0; // "no dongle" is logged once per absence, not on every retry
static int esp_cleanup_pending = 0; // esp_handle is the driver's cleanup-only handle from a failed install

static int esp_sdr_open(sdr_dev_t **out_dev, char const *dev_query, int verbose)
{
    UNUSED(verbose);
    int may_wait = !esp_opened_before;
    esp_opened_before = 1;
    if (esp_cleanup_pending) {
        // A failed install that could not unwind returned this handle: it is the only way to release what the
        // driver kept (workers, USB ownership), so finish that before installing again
        if (esp_rtl_sdr_uninstall(esp_handle) != ESP_OK) {
            print_log(LOG_ERROR, __func__, "esp_rtl_sdr_uninstall of a failed install did not finish; will retry");
            return -1;
        }
        esp_handle = NULL;
        esp_cleanup_pending = 0;
    }
    if (esp_handle == NULL) {
        esp_rtl_sdr_config_t config;
        esp_rtl_sdr_config_default(&config);
        if (rtl433_port_usb_ring_bytes)
            config.pull_ring_bytes = rtl433_port_usb_ring_bytes;
        if (rtl433_port_usb_task_priority)
            config.usb_task_priority = rtl433_port_usb_task_priority;
        config.usb_task_core_id = rtl433_port_usb_task_core;
        config.event_cb = esp_sdr_event_cb;
        config.event_ctx = NULL; // set per open below: the dev comes and goes, the handle doesn't
        config.delivery_mode = ESP_RTL_SDR_DELIVERY_READ; // rtl_433 pulls, like a socket
        esp_err_t err = esp_rtl_sdr_install(&config, &esp_handle);
        if (err == ESP_RTL_SDR_ERR_USB_SAFE_MODE) {
            // The driver's crash guard: the USB stack panicked during enumeration on several boots in a
            // row, so it stays off for this boot rather than boot-looping. Only a real latch reaches here.
            print_log(LOG_ERROR, __func__, "USB host disabled for this boot after repeated USB crashes; power-cycle to retry");
            esp_handle = NULL;
            return -1;
        }
        if (err != ESP_OK) {
            print_logf(LOG_ERROR, __func__, "esp_rtl_sdr_install failed: %s", esp_rtl_sdr_err_to_name(err));
            esp_cleanup_pending = esp_handle != NULL; // keep a cleanup-only handle, see above
            return -1;
        }
    }

    // The dongle enumerates asynchronously after the host library starts, so the first open (start-up,
    // right after the install, before the event loop runs) waits for it. Every later open is a retry from
    // timer_handler() on the event loop, which comes back every 1.5 s: it only looks, because waiting
    // there stalls HTTP and WebSocket for as long as the dongle is missing.
    esp_rtl_sdr_device_info_t info = {0};
    int waited_ms = 0;
    while (esp_rtl_sdr_get_device_info(esp_handle, &info) != ESP_OK || !info.present) {
        if (!may_wait || waited_ms >= ESP_SDR_ATTACH_WAIT_MS) {
            if (!esp_absent_logged)
                print_log(LOG_ERROR, __func__, "No supported RTL-SDR dongle on the USB host port");
            esp_absent_logged = 1;
            return -1;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        waited_ms += 100;
    }
    esp_absent_logged = 0;

    // Allocated only once the dongle is there: nothing to undo on the failure paths above
    sdr_dev_t *dev = calloc(1, sizeof(sdr_dev_t));
    if (!dev) {
        WARN_CALLOC("esp_sdr_open()");
        return -1;
    }
#ifdef THREADS
    pthread_mutex_init(&dev->lock, NULL);
#endif
    dev->esp_gain = -1;
    dev->esp_biastee = -1;
    dev->esp_digital_agc = -1;
    dev->esp_dev = esp_handle;
    esp_err_t err;

    // "esp:SERIAL" picks one dongle when several share a hub
    char const *serial = arg_param(dev_query);
    if (serial && *serial) {
        err = esp_rtl_sdr_select_device_serial(dev->esp_dev, serial);
        if (err != ESP_OK)
            print_logf(LOG_WARNING, __func__, "No dongle with serial %s (%s); using the first one",
                    serial, esp_rtl_sdr_err_to_name(err));
        esp_rtl_sdr_get_device_info(dev->esp_dev, &info);
    }

    print_logf(LOG_CRITICAL, "SDR", "Using USB device: %s, %s, SN: %s", info.manufacturer, info.product, info.serial);
    dev->sample_size = sizeof(uint8_t) * 2; // CU8
    dev->sample_signed = 0;

    size_t info_len = 41 + strlen(info.manufacturer) + strlen(info.product) + strlen(info.serial);
    dev->dev_info = malloc(info_len);
    if (!dev->dev_info) {
        WARN_MALLOC("esp_sdr_open()"); // dev_info stays NULL: get_dev_info reports none
    }
    else {
        snprintf(dev->dev_info, info_len, "{\"vendor\":\"%s\", \"product\":\"%s\", \"serial\":\"%s\"}",
                info.manufacturer, info.product, info.serial);
    }

    pthread_mutex_lock(&esp_active_lock);
    esp_active = dev->esp_dev;
    pthread_mutex_unlock(&esp_active_lock);

    *out_dev = dev;
    return 0;
}

// Gain can only be written once the interface is claimed, i.e. after the stream starts
static void esp_sdr_apply_gain(sdr_dev_t *dev)
{
    esp_err_t err;
    if (dev->esp_gain < 0)
        err = esp_rtl_sdr_set_tuner_gain_mode(dev->esp_dev, ESP_RTL_SDR_GAIN_MODE_AUTO);
    else
        err = esp_rtl_sdr_set_tuner_gain(dev->esp_dev, dev->esp_gain);
    if (err != ESP_OK)
        print_logf(LOG_WARNING, "SDR", "Setting tuner gain failed: %s", esp_rtl_sdr_err_to_name(err));
}

// Consecutive stream start failures back off (1 s, 2 s, 4 s ... 30 s) so a dongle that keeps failing is not
// hammered with a full init sequence on every watchdog restart (the gate is in esp_sdr_read_loop; a rate
// change's own restart and its fall-back are not throttled). Kept across sdr_open(): the dev is per open,
// the dongle is not. Any successful start clears it.
static unsigned esp_start_failures = 0;
static TickType_t esp_start_not_before = 0;

static int esp_sdr_start_stream(sdr_dev_t *dev)
{
    uint32_t freq = dev->esp_freq ? dev->esp_freq : ESP_SDR_DEFAULT_FREQ;
    uint32_t rate = dev->esp_rate ? dev->esp_rate : ESP_SDR_DEFAULT_RATE;
    if (dev->esp_ppm)
        esp_rtl_sdr_set_freq_correction(dev->esp_dev, dev->esp_ppm);
    esp_err_t err = esp_rtl_sdr_start_hz(dev->esp_dev, freq, rate);
    if (err == ESP_RTL_SDR_ERR_FAULT) {
        // A failed start (one USB error in the init table) or a dead stream leaves the driver in FAULT, and
        // start() refuses until stop() or reset() clears it. stop() drains and releases what is left, then
        // reset() clears FAULT; it refuses (ERR_BUSY) while transfers are still live, and the backoff below
        // gives them time.
        print_log(LOG_WARNING, "SDR", "USB SDR driver in FAULT; resetting it");
        esp_rtl_sdr_stop(dev->esp_dev, 0);
        esp_err_t rerr = esp_rtl_sdr_reset(dev->esp_dev);
        if (rerr != ESP_OK && esp_rtl_sdr_get_state(dev->esp_dev) != ESP_RTL_SDR_STATE_IDLE)
            print_logf(LOG_WARNING, "SDR", "USB SDR reset failed: %s", esp_rtl_sdr_err_to_name(rerr));
        err = esp_rtl_sdr_start_hz(dev->esp_dev, freq, rate);
    }
    if (err != ESP_OK) {
        unsigned backoff_ms = 1000u << (esp_start_failures < 5 ? esp_start_failures : 5);
        if (backoff_ms > ESP_SDR_START_BACKOFF_MAX_MS)
            backoff_ms = ESP_SDR_START_BACKOFF_MAX_MS;
        esp_start_failures++;
        esp_start_not_before = xTaskGetTickCount() + pdMS_TO_TICKS(backoff_ms);
        print_logf(LOG_ERROR, "SDR", "Starting the USB stream at %u Hz, %u S/s failed: %s (attempt %u, next in %u s)",
                freq, rate, esp_rtl_sdr_err_to_name(err), esp_start_failures, backoff_ms / 1000u);
        dev->esp_streaming = 0; // the reader gives up instead of spinning on NOT_STREAMING
        return -1;
    }
    esp_start_failures = 0;
    dev->esp_streaming = 1;
    esp_sdr_apply_gain(dev);
    // Like gain, these need the claimed interface
    if (dev->esp_biastee >= 0)
        esp_rtl_sdr_set_bias_tee(dev->esp_dev, dev->esp_biastee != 0);
    if (dev->esp_digital_agc >= 0)
        esp_rtl_sdr_set_rtl_agc(dev->esp_dev, dev->esp_digital_agc != 0);
    return 0;
}

// Throw away what the driver has buffered: a hot retune or rate change does not clear its pull ring, so
// whatever is in it was captured with the old settings
static void esp_sdr_discard_buffered(sdr_dev_t *dev, uint8_t *scratch, size_t len)
{
    size_t got;
    int rounds = 0;
    do {
        got = 0;
        if (esp_rtl_sdr_read(dev->esp_dev, scratch, len, 0, &got) != ESP_OK)
            break; // empty (timeout) or not streaming
    } while (got == len && ++rounds < 64); // a full read: there may be more
}

static int esp_sdr_read_loop(sdr_dev_t *dev, sdr_event_cb_t cb, void *ctx, uint32_t buf_num, uint32_t buf_len)
{
    size_t buffer_size = (size_t)buf_num * buf_len;
    if (dev->buffer_size != buffer_size) {
        free(dev->buffer);
        dev->buffer = malloc(buffer_size);
        if (!dev->buffer) {
            WARN_MALLOC("esp_sdr_read_loop()");
            return -1;
        }
        dev->buffer_size = buffer_size;
        dev->buffer_pos = 0;
    }

    if (!dev->esp_streaming) {
        if (esp_start_failures && (int32_t)(xTaskGetTickCount() - esp_start_not_before) < 0)
            return -1; // still backing off; the stall watchdog calls again
        if (esp_sdr_start_stream(dev) < 0)
            return -1;
    }

    // Every block is labelled with the settings it was captured with. A retune or rate change (main task)
    // bumps esp_tune_gen once it has taken effect; samples captured before it can still be in the driver's
    // ring, and a hop retunes while the previous block is being decoded, so the next block starts by
    // dropping them, and a block that a change landed in the middle of is dropped whole. That costs about
    // one block per hop, which used to be decoded at the new band's rate with its decoders anyway.
    uint32_t seen_disconnects = esp_disconnects; // one after this: NOT_STREAMING means unplugged, give up
    uint32_t seen_errors = esp_errors;           // one after this: the driver reported a dead or mistuned stream
    uint32_t seen_gen;
#ifdef THREADS
    pthread_mutex_lock(&dev->lock);
#endif
    seen_gen = dev->esp_tune_gen;
#ifdef THREADS
    pthread_mutex_unlock(&dev->lock);
#endif

    dev->running = 1;
    do {
        if (dev->buffer_pos + buf_len > buffer_size)
            dev->buffer_pos = 0;
        uint8_t *buffer = &dev->buffer[dev->buffer_pos];
        dev->buffer_pos += buf_len;

        uint32_t gen;
#ifdef THREADS
        pthread_mutex_lock(&dev->lock);
#endif
        gen = dev->esp_tune_gen;
#ifdef THREADS
        pthread_mutex_unlock(&dev->lock);
#endif
        if (gen != seen_gen) {
            esp_sdr_discard_buffered(dev, buffer, buf_len);
            seen_gen = gen;
        }

        size_t n_read = 0;
        int exit_acquire = 0;
        int not_streaming_ms = 0;
        while (n_read < buf_len) {
#ifdef THREADS
            pthread_mutex_lock(&dev->lock);
            exit_acquire = dev->exit_acquire;
            pthread_mutex_unlock(&dev->lock);
#endif
            if (exit_acquire || !dev->running)
                break;
            if (esp_errors != seen_errors) {
                // Stop delivering; rtl_433's stall watchdog restarts the input with a full start at the
                // requested frequency and rate.
                print_log(LOG_WARNING, "SDR", "USB SDR reported an error; restarting the input");
                dev->esp_streaming = 0;
                dev->running = 0;
                break;
            }
            size_t got = 0;
            esp_err_t err = esp_rtl_sdr_read(dev->esp_dev, &buffer[n_read], buf_len - n_read,
                    ESP_SDR_READ_TIMEOUT_MS, &got);
            if (err == ESP_OK) {
                n_read += got;
                not_streaming_ms = 0;
            }
            else if (err == ESP_RTL_SDR_ERR_NOT_STREAMING && dev->esp_streaming && esp_disconnects == seen_disconnects
                    && not_streaming_ms < ESP_SDR_NOT_STREAMING_MAX_MS) {
                vTaskDelay(pdMS_TO_TICKS(10)); // a rate change is restarting the stream
                not_streaming_ms += 10;
            }
            else if (err != ESP_RTL_SDR_ERR_TIMEOUT && err != ESP_ERR_TIMEOUT) {
                // Unplugged or faulted. Stop delivering; rtl_433's stall watchdog restarts the input.
                print_logf(LOG_WARNING, "SDR", "USB read failed: %s", esp_rtl_sdr_err_to_name(err));
                dev->esp_streaming = 0; // (the disconnect callback used to clear this, racing sdr_close)
                dev->running = 0;
                break;
            }
            // on timeout just go round: no samples yet, check exit_acquire again
        }
        if (exit_acquire)
            break;

#ifdef THREADS
        pthread_mutex_lock(&dev->lock);
#endif
        uint32_t sample_rate      = dev->sample_rate;
        uint32_t center_frequency = dev->center_frequency;
        gen                       = dev->esp_tune_gen;
#ifdef THREADS
        pthread_mutex_unlock(&dev->lock);
#endif
        if (gen != seen_gen)
            continue; // the settings changed while this block filled: part of it is the old band
        sdr_event_t ev = {
                .ev               = SDR_EV_DATA,
                .sample_rate      = sample_rate,
                .center_frequency = center_frequency,
                .buf              = buffer,
                .len              = n_read,
        };
        if (n_read > 0)
            cb(&ev, ctx);
        // our own stack high-water mark, for the health sensor (see rtl433_port.h)
        {
            static TickType_t last_hwm = 0;
            TickType_t now_ticks = xTaskGetTickCount();
            if (now_ticks - last_hwm > pdMS_TO_TICKS(1000)) {
                last_hwm = now_ticks;
                rtl433_port_acquire_stack_free = (unsigned)uxTaskGetStackHighWaterMark(NULL);
            }
        }
    } while (dev->running);

    return 0;
}

void sdr_abort(sdr_dev_t *dev)
{
    if (!dev)
        return;
#ifdef THREADS
    pthread_mutex_lock(&dev->lock);
    dev->exit_acquire = 1;
#endif
    dev->running = 0;
#ifdef THREADS
    pthread_mutex_unlock(&dev->lock);
#endif
    if (dev->esp_dev) {
        pthread_mutex_lock(&esp_active_lock);
        if (esp_active == dev->esp_dev)
            esp_active = NULL;
        pthread_mutex_unlock(&esp_active_lock);
        esp_rtl_sdr_stop(dev->esp_dev, 0); // a pending read returns NOT_STREAMING and the reader ends
        dev->esp_streaming = 0;
    }
}

#endif /* ESP_RTL_SDR */

/* Public API */

int sdr_open(sdr_dev_t **out_dev, char const *dev_query, int verbose)
{
    if (dev_query && !strncmp(dev_query, "rtl_tcp", 7))
        return rtltcp_open(out_dev, dev_query, verbose);

#ifdef ESP_RTL_SDR
    /* The USB host dongle is the only local input on the ESP32 */
    return esp_sdr_open(out_dev, dev_query, verbose);
#endif

#if !defined(RTLSDR) && !defined(SOAPYSDR)
    if (verbose)
        print_log(LOG_ERROR, __func__, "No input drivers (RTL-SDR or SoapySDR) compiled in.");
    return -1;
#endif

    /* Open RTLSDR by default or if index or serial given, if available */
    if (!dev_query || *dev_query == ':' || (*dev_query >= '0' && *dev_query <= '9')) {
#ifdef RTLSDR
        return sdr_open_rtl(out_dev, dev_query, verbose);
#else
        print_log(LOG_ERROR, __func__, "No input driver for RTL-SDR compiled in.");
        return -1;
#endif
    }

#ifdef SOAPYSDR
    UNUSED(soapysdr_set_bandwidth);
    UNUSED(soapysdr_direct_sampling);
    UNUSED(soapysdr_offset_tuning);

    /* Open SoapySDR otherwise, if available */
    return sdr_open_soapy(out_dev, dev_query, verbose);
#endif
    print_log(LOG_ERROR, __func__, "No input driver for SoapySDR compiled in.");

    return -1;
}

int sdr_close(sdr_dev_t *dev)
{
    if (!dev)
        return -1;

    int ret = sdr_stop(dev);

    if (dev->rtl_tcp)
        ret = rtltcp_close(dev->rtl_tcp);

#ifdef ESP_RTL_SDR
    if (dev->esp_dev) {
        pthread_mutex_lock(&esp_active_lock);
        if (esp_active == dev->esp_dev)
            esp_active = NULL;
        pthread_mutex_unlock(&esp_active_lock);
        esp_rtl_sdr_stop(dev->esp_dev, 0);
        dev->esp_streaming = 0;
        ret = 0; // the driver stays installed (see esp_handle)
    }
#endif

#ifdef SOAPYSDR
    if (dev->soapy_dev)
        ret = SoapySDRDevice_unmake(dev->soapy_dev);
#endif

#ifdef RTLSDR
    if (dev->rtlsdr_dev)
        ret = rtlsdr_close(dev->rtlsdr_dev);
#endif

#ifdef THREADS
    pthread_mutex_destroy(&dev->lock);
#endif

    free(dev->dev_info);
    free(dev->buffer);
    free(dev);
    return ret;
}

char const *sdr_get_dev_info(sdr_dev_t *dev)
{
    if (!dev)
        return NULL;

    return dev->dev_info;
}

int sdr_get_sample_size(sdr_dev_t *dev)
{
    if (!dev)
        return 0;

    return dev->sample_size;
}

int sdr_get_sample_signed(sdr_dev_t *dev)
{
    if (!dev)
        return 0;

    return dev->sample_signed;
}

int sdr_set_center_freq(sdr_dev_t *dev, uint32_t freq, int verbose)
{
    if (!dev)
        return -1;

#ifdef THREADS
#ifdef ESP_RTL_SDR
    // esp-idf's pthread_self() aborts when called from a task that was never pthread_create()'d, which
    // is every synchronous caller of this function on this port; track the acquire task ourselves instead
    if (rtl433_port_on_acquire_task()) {
        print_log(LOG_ERROR, __func__, "must not be called from acquire callback!");
        return -1;
    }
#else
    if (pthread_equal(dev->thread, pthread_self())) {
        fprintf(stderr, "%s: must not be called from acquire callback!\n", __func__);
        return -1;
    }
#endif
#endif

    int r = -1;

    if (dev->rtl_tcp) {
        dev->rtl_tcp_freq = freq;
        r = rtltcp_command(dev, RTLTCP_SET_FREQ, freq);
    }

#ifdef ESP_RTL_SDR
    if (dev->esp_dev) {
        dev->esp_freq = freq;
        // idle: remembered for the stream start; streaming: a hot retune between bulk transfers
        r = esp_rtl_sdr_set_center_freq(dev->esp_dev, freq) == ESP_OK ? 0 : -1;
    }
#endif

#ifdef SOAPYSDR
    SoapySDRKwargs args = {0};
    if (dev->soapy_dev) {
        r = SoapySDRDevice_setFrequency(dev->soapy_dev, SOAPY_SDR_RX, 0, (double)freq, &args);
    }
#endif

#ifdef RTLSDR
    if (dev->rtlsdr_dev) {
        r = rtlsdr_set_center_freq(dev->rtlsdr_dev, freq);
        print_logf(LOG_DEBUG, "SDR", "rtlsdr_set_center_freq %u = %d", freq, r);
    }
#endif

    if (verbose) {
        if (r < 0)
            print_log(LOG_WARNING, __func__, "Failed to set center freq.");
        else
            print_logf(LOG_NOTICE, "SDR", "Tuned to %s, sampling at %u S/s.", nice_freq(sdr_get_center_freq(dev)), sdr_get_sample_rate(dev));
    }

    if (r < 0)
        return r; // a failed retune leaves the device where it was: keep labelling blocks with that

#ifdef THREADS
    pthread_mutex_lock(&dev->lock);
#endif
    dev->center_frequency = freq;
#ifdef ESP_RTL_SDR
    dev->esp_tune_gen++; // the reader drops what the driver buffered before this (see esp_sdr_read_loop)
#endif
#ifdef THREADS
    pthread_mutex_unlock(&dev->lock);
#endif

    return r;
}

uint32_t sdr_get_center_freq(sdr_dev_t *dev)
{
    if (!dev)
        return 0;

    if (dev->rtl_tcp)
        return dev->rtl_tcp_freq;

#ifdef ESP_RTL_SDR
    if (dev->esp_dev) {
        uint32_t hz = 0;
        esp_rtl_sdr_get_center_freq(dev->esp_dev, &hz);
        return hz ? hz : dev->esp_freq;
    }
#endif

#ifdef SOAPYSDR
    if (dev->soapy_dev)
        return (uint32_t)SoapySDRDevice_getFrequency(dev->soapy_dev, SOAPY_SDR_RX, 0);
#endif

#ifdef RTLSDR
    if (dev->rtlsdr_dev)
        return rtlsdr_get_center_freq(dev->rtlsdr_dev);
#endif

    return 0;
}

int sdr_set_freq_correction(sdr_dev_t *dev, int ppm, int verbose)
{
    if (!dev)
        return -1;

#ifdef THREADS
#ifdef ESP_RTL_SDR
    // esp-idf's pthread_self() aborts when called from a task that was never pthread_create()'d, which
    // is every synchronous caller of this function on this port; track the acquire task ourselves instead
    if (rtl433_port_on_acquire_task()) {
        print_log(LOG_ERROR, __func__, "must not be called from acquire callback!");
        return -1;
    }
#else
    if (pthread_equal(dev->thread, pthread_self())) {
        fprintf(stderr, "%s: must not be called from acquire callback!\n", __func__);
        return -1;
    }
#endif
#endif

    int r = -1;

    if (dev->rtl_tcp)
        r = rtltcp_command(dev, RTLTCP_SET_FREQ_CORRECTION, ppm);

#ifdef ESP_RTL_SDR
    if (dev->esp_dev) {
        dev->esp_ppm = ppm;
        r = esp_rtl_sdr_set_freq_correction(dev->esp_dev, ppm) == ESP_OK ? 0 : -1;
    }
#endif

#ifdef SOAPYSDR
    if (dev->soapy_dev)
        r = SoapySDRDevice_setFrequencyComponent(dev->soapy_dev, SOAPY_SDR_RX, 0, "CORR", (double)ppm, NULL);
#endif

#ifdef RTLSDR
    if (dev->rtlsdr_dev) {
        r = rtlsdr_set_freq_correction(dev->rtlsdr_dev, ppm);
        if (r == -2)
            r = 0; // -2 is not an error code
    }
#endif

    if (verbose) {
        if (r < 0)
            print_log(LOG_WARNING, __func__, "Failed to set frequency correction.");
        else
            print_logf(LOG_NOTICE, "SDR", "Frequency correction set to %d ppm.", ppm);
    }
    return r;
}

int sdr_set_auto_gain(sdr_dev_t *dev, int verbose)
{
    if (!dev)
        return -1;

#ifdef THREADS
#ifdef ESP_RTL_SDR
    // esp-idf's pthread_self() aborts when called from a task that was never pthread_create()'d, which
    // is every synchronous caller of this function on this port; track the acquire task ourselves instead
    if (rtl433_port_on_acquire_task()) {
        print_log(LOG_ERROR, __func__, "must not be called from acquire callback!");
        return -1;
    }
#else
    if (pthread_equal(dev->thread, pthread_self())) {
        fprintf(stderr, "%s: must not be called from acquire callback!\n", __func__);
        return -1;
    }
#endif
#endif

    int r = -1;

    if (dev->rtl_tcp)
        r = rtltcp_command(dev, RTLTCP_SET_GAIN_MODE, 0);

#ifdef ESP_RTL_SDR
    if (dev->esp_dev) {
        dev->esp_gain = -1;
        r = 0;
        if (dev->esp_streaming)
            esp_sdr_apply_gain(dev);
    }
#endif

#ifdef SOAPYSDR
    if (dev->soapy_dev)
        r = soapysdr_auto_gain(dev->soapy_dev, verbose);
#endif

#ifdef RTLSDR
    if (dev->rtlsdr_dev)
        r = rtlsdr_set_tuner_gain_mode(dev->rtlsdr_dev, 0);
#endif

    if (verbose) {
        if (r < 0)
            print_log(LOG_WARNING, __func__, "Failed to enable automatic gain.");
        else
            print_log(LOG_NOTICE, "SDR", "Tuner gain set to Auto.");
    }
    return r;
}

int sdr_set_tuner_gain(sdr_dev_t *dev, char const *gain_str, int verbose)
{
    if (!dev)
        return -1;

#ifdef THREADS
#ifdef ESP_RTL_SDR
    // esp-idf's pthread_self() aborts when called from a task that was never pthread_create()'d, which
    // is every synchronous caller of this function on this port; track the acquire task ourselves instead
    if (rtl433_port_on_acquire_task()) {
        print_log(LOG_ERROR, __func__, "must not be called from acquire callback!");
        return -1;
    }
#else
    if (pthread_equal(dev->thread, pthread_self())) {
        fprintf(stderr, "%s: must not be called from acquire callback!\n", __func__);
        return -1;
    }
#endif
#endif

    int r = -1;

    if (!gain_str || !*gain_str) {
        /* Enable automatic gain */
        return sdr_set_auto_gain(dev, verbose);
    }

#ifdef SOAPYSDR
    /* Enable manual gain */
    if (dev->soapy_dev)
        return soapysdr_gain_str_set(dev->soapy_dev, gain_str, verbose);
#endif

    int gain = (int)(atof(gain_str) * 10); /* tenths of a dB */
    if (gain == 0) {
        /* Enable automatic gain */
        return sdr_set_auto_gain(dev, verbose);
    }

    if (dev->rtl_tcp) {
        return rtltcp_command(dev, RTLTCP_SET_GAIN_MODE, 1)
                || rtltcp_command(dev, RTLTCP_SET_GAIN, gain);
    }

#ifdef ESP_RTL_SDR
    if (dev->esp_dev) {
        dev->esp_gain = gain;
        if (dev->esp_streaming)
            esp_sdr_apply_gain(dev);
        if (verbose)
            print_logf(LOG_NOTICE, "SDR", "Tuner gain set to %f dB.", gain / 10.0);
        return 0;
    }
#endif

#ifdef RTLSDR
    /* Enable manual gain */
    r = rtlsdr_set_tuner_gain_mode(dev->rtlsdr_dev, 1);
    if (verbose)
        if (r < 0)
            print_log(LOG_WARNING, __func__, "Failed to enable manual gain.");

    /* Set the tuner gain */
    gain = rtlsdr_find_tuner_gain(dev, gain, verbose);

    /* Fix for FitiPower FC0012: set gain to minimum before desired value */
    if (rtlsdr_get_tuner_type(dev->rtlsdr_dev) == RTLSDR_TUNER_FC0012) {
        int minGain = -99;
        minGain = rtlsdr_find_tuner_gain(dev, minGain, verbose);

        r = rtlsdr_set_tuner_gain(dev->rtlsdr_dev, minGain);
        if (verbose) {
            if (r < 0)
                print_log(LOG_WARNING, __func__, "Failed to set initial gain.");
            else
                print_logf(LOG_NOTICE, "SDR", "Set initial gain for FC0012 to %f dB.", minGain / 10.0);
        }
    }

    r = rtlsdr_set_tuner_gain(dev->rtlsdr_dev, gain);
    if (verbose) {
        if (r < 0)
            print_log(LOG_WARNING, __func__, "Failed to set tuner gain.");
        else
            print_logf(LOG_NOTICE, "SDR", "Tuner gain set to %f dB.", gain / 10.0);
    }
#endif

    return r;
}

int sdr_set_antenna(sdr_dev_t *dev, char const *antenna_str, int verbose)
{
    if (!dev)
        return -1;

    POSSIBLY_UNUSED(verbose);
    int r = -1;

    if (!antenna_str)
        return 0;

#ifdef SOAPYSDR
    if (dev->soapy_dev) {
        r = SoapySDRDevice_setAntenna(dev->soapy_dev, SOAPY_SDR_RX, 0, antenna_str);

        if (verbose) {
            if (r < 0)
                print_log(LOG_WARNING, __func__, "Failed to set antenna.");

            // report the antenna that is actually used
            char *antenna = SoapySDRDevice_getAntenna(dev->soapy_dev, SOAPY_SDR_RX, 0);
            print_logf(LOG_NOTICE, "SDR", "Antenna set to '%s'.", antenna);
            free(antenna);
        }
        return r;
    }
#endif

  // currently only SoapySDR supports devices with multiple antennas
  print_log(LOG_WARNING, __func__, "Antenna selection only available for SoapySDR devices");

  return r;
}

int sdr_set_sample_rate(sdr_dev_t *dev, uint32_t rate, int verbose)
{
    if (!dev)
        return -1;

#ifdef THREADS
#ifdef ESP_RTL_SDR
    // esp-idf's pthread_self() aborts when called from a task that was never pthread_create()'d, which
    // is every synchronous caller of this function on this port; track the acquire task ourselves instead
    if (rtl433_port_on_acquire_task()) {
        print_log(LOG_ERROR, __func__, "must not be called from acquire callback!");
        return -1;
    }
#else
    if (pthread_equal(dev->thread, pthread_self())) {
        fprintf(stderr, "%s: must not be called from acquire callback!\n", __func__);
        return -1;
    }
#endif
#endif

    int r = -1;

    if (dev->rtl_tcp) {
        dev->rtl_tcp_rate = rate;
        r = rtltcp_command(dev, RTLTCP_SET_SAMPLE_RATE, rate);
    }

#ifdef ESP_RTL_SDR
    if (dev->esp_dev) {
        if (!esp_rtl_sdr_is_rate_supported(rate)) {
            print_logf(LOG_ERROR, "SDR", "%u S/s is not supported (use 225k-300k or 900k-3.2M)", rate);
            r = -1;
        }
        else if (dev->esp_streaming && rate != dev->esp_rate) {
            // A hop to a band with a different rate: the driver rewrites the resampler between bulk
            // transfers. If it can't (older driver), restart the stream at the new rate now, not at some
            // later retune: blocks are labelled with dev->sample_rate, which changes when this returns.
            uint32_t old_rate = dev->esp_rate;
            dev->esp_rate = rate;
            if (esp_rtl_sdr_set_sample_rate(dev->esp_dev, rate) == ESP_OK) {
                r = 0;
            }
            else {
                esp_rtl_sdr_stop(dev->esp_dev, 0);
                r = esp_sdr_start_stream(dev);
                if (r < 0) {
                    dev->esp_rate = old_rate; // carry on at the rate the blocks are still labelled with
                    esp_sdr_start_stream(dev);
                }
            }
        }
        else if (dev->esp_streaming) {
            r = 0; // already streaming at this rate
        }
        else {
            // idle: remembered for the stream start
            r = esp_rtl_sdr_set_sample_rate(dev->esp_dev, rate) == ESP_OK ? 0 : -1;
            if (r == 0)
                dev->esp_rate = rate;
        }
    }
#endif

#ifdef SOAPYSDR
    if (dev->soapy_dev)
        r = SoapySDRDevice_setSampleRate(dev->soapy_dev, SOAPY_SDR_RX, 0, (double)rate);
#endif

#ifdef RTLSDR
    if (dev->rtlsdr_dev)
        r = rtlsdr_set_sample_rate(dev->rtlsdr_dev, rate);
#endif

    if (verbose) {
        if (r < 0)
            print_log(LOG_WARNING, __func__, "Failed to set sample rate.");
        else
            print_logf(LOG_NOTICE, "SDR", "Sample rate set to %u S/s.", sdr_get_sample_rate(dev)); // Unfortunately, doesn't return real rate
    }

    if (r < 0)
        return r; // blocks keep the rate the device really runs at

#ifdef THREADS
    pthread_mutex_lock(&dev->lock);
#endif
    dev->sample_rate = rate;
#ifdef ESP_RTL_SDR
    dev->esp_tune_gen++; // as for a retune
#endif
#ifdef THREADS
    pthread_mutex_unlock(&dev->lock);
#endif

    return r;
}

uint32_t sdr_get_sample_rate(sdr_dev_t *dev)
{
    if (!dev)
        return 0;

    if (dev->rtl_tcp)
        return dev->rtl_tcp_rate;

#ifdef ESP_RTL_SDR
    if (dev->esp_dev)
        return dev->esp_rate;
#endif

#ifdef SOAPYSDR
    if (dev->soapy_dev)
        return (uint32_t)SoapySDRDevice_getSampleRate(dev->soapy_dev, SOAPY_SDR_RX, 0);
#endif

#ifdef RTLSDR
    if (dev->rtlsdr_dev)
        return rtlsdr_get_sample_rate(dev->rtlsdr_dev);
#endif

    return 0;
}

int sdr_apply_settings(sdr_dev_t *dev, char const *sdr_settings, int verbose)
{
    if (!dev)
        return -1;

    POSSIBLY_UNUSED(verbose);
    int r = 0;

    if (!sdr_settings || !*sdr_settings)
        return 0;

#ifdef ESP_RTL_SDR
    if (dev->esp_dev) {
        while (sdr_settings && *sdr_settings) {
            char const *val = NULL;
            if (kwargs_match(sdr_settings, "biastee", &val)) {
                dev->esp_biastee = atobv(val, 1);
                if (dev->esp_streaming)
                    esp_rtl_sdr_set_bias_tee(dev->esp_dev, dev->esp_biastee != 0);
            }
            else if (kwargs_match(sdr_settings, "digital_agc", &val)) {
                dev->esp_digital_agc = atobv(val, 1);
                if (dev->esp_streaming)
                    esp_rtl_sdr_set_rtl_agc(dev->esp_dev, dev->esp_digital_agc != 0);
            }
            else {
                print_logf(LOG_ERROR, __func__, "Unsupported setting for the USB SDR: %s", sdr_settings);
                r = -1;
            }
            sdr_settings = kwargs_skip(sdr_settings);
        }
        return r;
    }
#endif

    if (dev->rtl_tcp) {
        while (sdr_settings && *sdr_settings) {
            char const *val = NULL;
            // This mirrors the settings of SoapyRTLSDR
            if (kwargs_match(sdr_settings, "direct_samp", &val)) {
                int direct_sampling = atoiv(val, 1);
                r = rtltcp_command(dev, RTLTCP_SET_DIRECT_SAMPLING, direct_sampling);
            }
            else if (kwargs_match(sdr_settings, "offset_tune", &val)) {
                int offset_tuning = atobv(val, 1);
                r = rtltcp_command(dev, RTLTCP_SET_OFFSET_TUNING, offset_tuning);
            }
            else if (kwargs_match(sdr_settings, "digital_agc", &val)) {
                int digital_agc = atobv(val, 1);
                r = rtltcp_command(dev, RTLTCP_SET_AGC_MODE, digital_agc);
            }
            else if (kwargs_match(sdr_settings, "biastee", &val)) {
                int biastee = atobv(val, 1);
                r = rtltcp_command(dev, RTLTCP_SET_BIAS_TEE, biastee);
            }
            else {
                print_logf(LOG_ERROR, __func__, "Unknown rtl_tcp setting: %s", sdr_settings);
                return -1;
            }
            sdr_settings = kwargs_skip(sdr_settings);
        }
        return r;
    }

#ifdef SOAPYSDR
    if (dev->soapy_dev) {
        SoapySDRKwargs settings = SoapySDRKwargs_fromString(sdr_settings);
        for (size_t i = 0; i < settings.size; ++i) {
            const char *key   = settings.keys[i];
            const char *value = settings.vals[i];
            if (!key) {
                continue;
            }
            if (verbose) {
                print_logf(LOG_NOTICE, "SDR", "Setting %s to %s", key, value);
            }
            if (!strcmp(key, "antenna")) {
                if (SoapySDRDevice_setAntenna(dev->soapy_dev, SOAPY_SDR_RX, 0, value) != 0) {
                    r = -1;
                    print_logf(LOG_WARNING, __func__, "Antenna setting failed: %s", SoapySDRDevice_lastError());
                }
            }
            else if (!strcmp(key, "bandwidth")) {
                uint32_t f_value = atouint32_metric(value, "-t bandwidth= ");
                if (SoapySDRDevice_setBandwidth(dev->soapy_dev, SOAPY_SDR_RX, 0, (double)f_value) != 0) {
                    r = -1;
                    print_logf(LOG_WARNING, __func__, "Bandwidth setting failed: %s", SoapySDRDevice_lastError());
                }
            }
            else {
                if (SoapySDRDevice_writeSetting(dev->soapy_dev, key, value) != 0) {
                    r = -1;
                    print_logf(LOG_WARNING, __func__, "sdr setting failed: %s", SoapySDRDevice_lastError());
                }
            }
        }
        SoapySDRKwargs_clear(&settings);
        return r;
    }
#endif

#ifdef RTLSDR
    if (dev->rtlsdr_dev) {
        while (sdr_settings && *sdr_settings) {
            char const *val = NULL;
            // This mirrors the settings of SoapyRTLSDR
            if (kwargs_match(sdr_settings, "direct_samp", &val)) {
                int direct_sampling = atoiv(val, 1);
                r = rtlsdr_set_direct_sampling(dev->rtlsdr_dev, direct_sampling);
            }
            else if (kwargs_match(sdr_settings, "offset_tune", &val)) {
                int offset_tuning = atobv(val, 1);
                r = rtlsdr_set_offset_tuning(dev->rtlsdr_dev, offset_tuning);
            }
            else if (kwargs_match(sdr_settings, "digital_agc", &val)) {
                int digital_agc = atobv(val, 1);
                r = rtlsdr_set_agc_mode(dev->rtlsdr_dev, digital_agc);
            }
            else if (kwargs_match(sdr_settings, "biastee", &val)) {
#if defined(__linux__) && (defined(__GNUC__) || defined(__clang__))
                // check weak link for Linux with older rtlsdr
                if (!rtlsdr_set_bias_tee) {
                    print_log(LOG_ERROR, __func__, "This librtlsdr version does not support biastee setting");
                    return -1;
                }
#endif
                int biastee = atobv(val, 1);
                r = rtlsdr_set_bias_tee(dev->rtlsdr_dev, biastee);
            }
            else {
                print_logf(LOG_ERROR, __func__, "Unknown RTLSDR setting: %s", sdr_settings);
                return -1;
            }
            sdr_settings = kwargs_skip(sdr_settings);
        }
        return r;
    }
#endif

    print_log(LOG_WARNING, __func__, "sdr settings not available."); // no open device

    return -1;
}

int sdr_activate(sdr_dev_t *dev)
{
    if (!dev)
        return -1;

#ifdef SOAPYSDR
    if (dev->soapy_dev) {
        if (SoapySDRDevice_activateStream(dev->soapy_dev, dev->soapy_stream, 0, 0, 0) != 0) {
            print_log(LOG_ERROR, __func__, "Failed to activate stream");
            exit(1);
        }
    }
#endif

    return 0;
}

int sdr_deactivate(sdr_dev_t *dev)
{
    if (!dev)
        return -1;

#ifdef SOAPYSDR
    if (dev->soapy_dev) {
        SoapySDRDevice_deactivateStream(dev->soapy_dev, dev->soapy_stream, 0, 0);
        SoapySDRDevice_closeStream(dev->soapy_dev, dev->soapy_stream);
    }
#endif

    return 0;
}

int sdr_reset(sdr_dev_t *dev, int verbose)
{
    if (!dev)
        return -1;

    int r = 0;

#ifdef RTLSDR
    if (dev->rtlsdr_dev)
        r = rtlsdr_reset_buffer(dev->rtlsdr_dev);
#endif

    if (verbose) {
        if (r < 0)
            print_log(LOG_WARNING, __func__, "Failed to reset buffers.");
    }
    return r;
}

int sdr_start_sync(sdr_dev_t *dev, sdr_event_cb_t cb, void *ctx, uint32_t buf_num, uint32_t buf_len)
{
    if (!dev)
        return -1;

    if (buf_num == 0)
        buf_num = SDR_DEFAULT_BUF_NUMBER;
    if (buf_len == 0)
        buf_len = SDR_DEFAULT_BUF_LENGTH;

    if (dev->rtl_tcp)
        return rtltcp_read_loop(dev, cb, ctx, buf_num, buf_len);

#ifdef ESP_RTL_SDR
    if (dev->esp_dev)
        return esp_sdr_read_loop(dev, cb, ctx, buf_num, buf_len);
#endif

#ifdef SOAPYSDR
    if (dev->soapy_dev)
        return soapysdr_read_loop(dev, cb, ctx, buf_num, buf_len);
#endif

#ifdef RTLSDR
    if (dev->rtlsdr_dev)
        return rtlsdr_read_loop(dev, cb, ctx, buf_num, buf_len);
#endif

    return -1;
}

int sdr_stop_sync(sdr_dev_t *dev)
{
    if (!dev)
        return -1;

    if (dev->rtl_tcp) {
        dev->running = 0;
        return 0;
    }

#ifdef ESP_RTL_SDR
    if (dev->esp_dev) {
        dev->running = 0;
        return 0;
    }
#endif

#ifdef SOAPYSDR
    if (dev->soapy_dev) {
        dev->running = 0;
        return 0;
    }
#endif

#ifdef RTLSDR
    if (dev->rtlsdr_dev) {
        dev->running = 0;
        return rtlsdr_cancel_async(dev->rtlsdr_dev);
    }
#endif

    return -1;
}

#ifdef SOAPYSDR
static void soapysdr_log_handler(const SoapySDRLogLevel level, const char *message)
{
    // Our log levels are compatible with SoapySDR.
    print_log((log_level_t)level, "SoapySDR", message);
}
#endif

void sdr_redirect_logging(void)
{
#ifdef SOAPYSDR
    SoapySDR_registerLogHandler(soapysdr_log_handler);
#endif
}

/* threading */

#ifdef THREADS
static THREAD_RETURN THREAD_CALL acquire_thread(void *arg)
{
    sdr_dev_t *dev = arg;
#ifdef ESP_RTL_SDR
    rtl433_port_note_acquire_task(); // record our identity before anything below can call back into a setter
#endif
    print_log(LOG_DEBUG, __func__, "acquire_thread enter...");

    int r = sdr_start_sync(dev, dev->async_cb, dev->async_ctx, dev->buf_num, dev->buf_len);
    // if (cfg->verbosity > 1)
    print_log(LOG_DEBUG, __func__, "acquire_thread async stop...");

    if (r < 0) {
        print_logf(LOG_ERROR, "SDR", "async read failed (%d).", r);
    }

//    sdr_event_t ev = {
//            .ev  = SDR_EV_QUIT,
//    };
//    dev->async_cb(&ev, dev->async_ctx);

    print_log(LOG_DEBUG, __func__, "acquire_thread done...");
    return (THREAD_RETURN)(intptr_t)r;
}

int sdr_start(sdr_dev_t *dev, sdr_event_cb_t async_cb, void *async_ctx, uint32_t buf_num, uint32_t buf_len)
{
    if (!dev)
        return -1;

    dev->async_cb = async_cb;
    dev->async_ctx = async_ctx;
    dev->buf_num = buf_num;
    dev->buf_len = buf_len;

#ifndef _WIN32
    // Block all signals from the worker thread
    sigset_t sigset;
    sigset_t oldset;
    sigfillset(&sigset);
    pthread_sigmask(SIG_SETMASK, &sigset, &oldset);
#endif
    int r = pthread_create(&dev->thread, NULL, acquire_thread, dev);
#ifndef _WIN32
    pthread_sigmask(SIG_SETMASK, &oldset, NULL);
#endif
    if (r) {
        fprintf(stderr, "%s: error in pthread_create, rc: %d\n", __func__, r);
    }
    return r;
}

int sdr_stop(sdr_dev_t *dev)
{
    if (!dev)
        return -1;

#ifdef ESP_RTL_SDR
    // esp-idf's pthread_self() aborts when called from a task that was never pthread_create()'d, which
    // is every synchronous caller of this function on this port; track the acquire task ourselves instead
    if (rtl433_port_on_acquire_task()) {
        print_log(LOG_ERROR, __func__, "must not be called from acquire callback!");
        return -1;
    }
#else
    if (pthread_equal(dev->thread, pthread_self())) {
        fprintf(stderr, "%s: must not be called from acquire callback!\n", __func__);
        return -1;
    }
#endif

    print_log(LOG_DEBUG, __func__, "EXITING...");
    pthread_mutex_lock(&dev->lock);
    if (dev->exit_acquire) {
        pthread_mutex_unlock(&dev->lock);
        print_log(LOG_DEBUG, __func__, "Already exiting.");
        return 0;
    }
    dev->exit_acquire = 1; // for rtl_tcp and SoapySDR
    sdr_stop_sync(dev); // for rtlsdr
    pthread_mutex_unlock(&dev->lock);

    print_log(LOG_DEBUG, __func__, "JOINING...");
    int r = pthread_join(dev->thread, NULL);
    if (r) {
        fprintf(stderr, "%s: error in pthread_join, rc: %d\n", __func__, r);
    }

    print_log(LOG_DEBUG, __func__, "EXITED.");
    return r;
}
#else
int sdr_start(sdr_dev_t *dev, sdr_event_cb_t cb, void *ctx, uint32_t buf_num, uint32_t buf_len)
{
    UNUSED(dev);
    UNUSED(cb);
    UNUSED(ctx);
    UNUSED(buf_num);
    UNUSED(buf_len);
    print_log(LOG_ERROR, __func__, "rtl_433 compiled without thread support, SDR inputs not available.");
    return -1;
}
int sdr_stop(sdr_dev_t *dev)
{
    UNUSED(dev);
    return -1;
}
#endif
