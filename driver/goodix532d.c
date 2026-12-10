/*
 * Goodix 27c6:532d (53xd family, GF5298 / GM168SEC) driver for libfprint-tod.
 *
 * Built as a libfprint TOD (Touch OEM Driver) module. Protocol and command
 * sequence follow goodix-fp-dump's driver_53xd.py (goodix-fp-linux-dev),
 * with three changes found while tuning on a real XPS 13 9310 2-in-1:
 *   - DAC calibration values are read from the chip's own OTP
 *     (bytes 41..43 for frames, 44..46 for finger images)
 *   - the finger-detect (FDT) base is computed from a live FDT reading
 *     before every scan instead of using hard-coded values
 *   - a missing ACK before a reply is tolerated
 *
 * PRE-REQUISITE: the sensor must already run GF5298_GM168SEC_APP_13016 with
 * the all-zero PSK (see goodix-fp-dump). This driver only *checks* that; it
 * never erases, flashes or writes keys.
 *
 * This library is free software; you can redistribute it and/or modify it
 * under the terms of the GNU Lesser General Public License as published by
 * the Free Software Foundation; either version 2.1 of the License, or (at
 * your option) any later version.
 */

#define FP_COMPONENT "goodix532d"

#include <drivers_api.h>
#include <gmodule.h>
#include <gusb.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "goodix532d_data.h"
#include "sigfm/sigfm.h"

#define G532_MIN_KEYPOINTS    25
#define G532_MAX_KEYPOINTS    250 /* above this the frame is sensor noise, not a finger */
#define G532_DEFAULT_THRESHOLD 40
#define G532_PRINT_VERSION    1

#define G532_VID              0x27c6
#define G532_PID              0x532d
#define G532_IFACE            0
#define G532_EP_OUT           0x01
#define G532_EP_IN            0x83
#define G532_RX_SIZE          0x10000
#define G532_TIMEOUT          2000

#define G532_FIRMWARE         "GF5298_GM168SEC_APP_13016"
#define G532_PSK_FLAGS        0xbb020001

#define G532_SENSOR_W         64
#define G532_SENSOR_H         80
#define G532_SCALE            2
/* rows/cols 0 and last are dead; width must stay a multiple of 4 for pixman */
#define G532_CROP_X           2
#define G532_CROP_Y           1
#define G532_CROP_W           (G532_SENSOR_W - 2 * G532_CROP_X)
#define G532_CROP_H           (G532_SENSOR_H - 2 * G532_CROP_Y)
#define G532_IMG_W            (G532_CROP_W * G532_SCALE)
#define G532_IMG_H            (G532_CROP_H * G532_SCALE)
#define G532_FRAME_PLAIN      7684 /* decrypted image record incl. 4 byte trailer */
#define G532_FRAME_BYTES      7680 /* 5120 12-bit pixels, 4 pixels per 6 bytes */

#define FLAGS_PROTO           0xa0
#define FLAGS_TLS             0xb0
#define FLAGS_TLS_DATA        0xb2

#define CMD_NOP               0x00
#define CMD_GET_IMAGE         0x20
#define CMD_FDT_DOWN          0x32
#define CMD_FDT_MODE          0x36
#define CMD_SLEEP             0x60
#define CMD_WRITE_REG         0x80
#define CMD_READ_REG          0x82
#define CMD_UPLOAD_CONFIG     0x90
#define CMD_RESET             0xa2
#define CMD_READ_OTP          0xa6
#define CMD_FW_VERSION        0xa8
#define CMD_QUERY_MCU         0xae
#define CMD_ACK               0xb0
#define CMD_TLS_REQUEST       0xd0
#define CMD_PSK_READ          0xe4

typedef enum {
  EXPECT_NONE,   /* done once written */
  EXPECT_ACK,    /* wait for the ACK (or, tolerated, the reply) */
  EXPECT_REPLY,  /* wait for the protocol reply of the same command */
  EXPECT_PACK,   /* wait for a raw pack with given flags (TLS) */
  EXPECT_DRAIN,  /* read until timeout, discard */
} ExpectKind;

struct _FpiDeviceGoodix532d
{
  FpDevice      parent;

  /* current transaction */
  guint8        cmd;
  ExpectKind    expect;
  guint8        expect_flags;
  gboolean      timeout_ok;
  guint         timeout_ms;
  GByteArray   *rx;
  void          (*cb)(FpDevice *dev, const guint8 *data, gsize len, GError *error);

  FpiSsm       *ssm;
  FpImage      *last_image;
  GPtrArray    *enroll_blobs; /* GBytes: serialized sigfm info per touch */

  /* TLS */
  SSL_CTX      *ctx;
  SSL          *ssl;
  BIO          *rbio;
  BIO          *wbio;
  int           tls_reads;

  /* calibration */
  guint8        dac[8];
  guint8        dac_finger[8];
  guint8        fdt_base[16];
  double        fdt_ref_mean;
  double        fdt_down_mean;
  gboolean      have_ref;      /* a previous touch exists: wait for lift first */
  guint         lift_polls;    /* polls since the lift wait started */
  guint         lift_stable;   /* consecutive polls with a steady reading */
  double        lift_prev;
  guint16       bg[G532_SENSOR_W * G532_SENSOR_H];
};

G_DECLARE_FINAL_TYPE (FpiDeviceGoodix532d, fpi_device_goodix532d, FPI,
                      DEVICE_GOODIX532D, FpDevice);
G_DEFINE_TYPE (FpiDeviceGoodix532d, fpi_device_goodix532d, FP_TYPE_DEVICE);

static const FpIdEntry id_table[] = {
  { .vid = G532_VID, .pid = G532_PID },
  { .vid = 0, .pid = 0 },
};

/* ------------------------------------------------------------------------ */
/* Framing                                                                  */

static guint8 *
encode_pack (guint8 flags, const guint8 *payload, gsize len, gsize *out_len)
{
  gsize total = 4 + len;
  gsize padded = (total + 63) / 64 * 64;
  guint8 *buf = g_malloc0 (padded);

  buf[0] = flags;
  buf[1] = len & 0xff;
  buf[2] = (len >> 8) & 0xff;
  buf[3] = (buf[0] + buf[1] + buf[2]) & 0xff;
  memcpy (buf + 4, payload, len);
  *out_len = padded;
  return buf;
}

static guint8 *
encode_protocol (guint8 cmd, const guint8 *payload, gsize len, gsize *out_len)
{
  guint8 *buf = g_malloc (len + 4);
  guint sum = 0;

  buf[0] = cmd;
  buf[1] = (len + 1) & 0xff;
  buf[2] = ((len + 1) >> 8) & 0xff;
  if (len)
    memcpy (buf + 3, payload, len);
  for (gsize i = 0; i < len + 3; i++)
    sum += buf[i];
  buf[len + 3] = cmd == CMD_NOP ? 0x88 : (0xaa - sum) & 0xff;
  *out_len = len + 4;
  return buf;
}

/* ------------------------------------------------------------------------ */
/* Transactions: write one pack, then read until the expected answer        */

static void read_next (FpDevice *dev);

static void
finish (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  void (*cb)(FpDevice *, const guint8 *, gsize, GError *) = self->cb;

  self->cb = NULL;
  g_byte_array_set_size (self->rx, 0);
  cb (dev, data, len, error);
}

/* Returns TRUE when the transaction is finished. */
static gboolean
handle_pack (FpDevice *dev, guint8 flags, const guint8 *p, gsize len)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (self->expect == EXPECT_DRAIN)
    return FALSE;

  if (flags == FLAGS_PROTO && len >= 4)
    {
      guint8 cmd = p[0];
      gsize plen = p[1] | (p[2] << 8);
      const guint8 *body = p + 3;
      gsize blen = plen > 0 ? plen - 1 : 0;

      if (3 + plen > len)
        {
          fp_warn ("short protocol message for 0x%02x", cmd);
          return FALSE;
        }

      if (cmd == CMD_ACK)
        {
          if (blen >= 1 && body[0] == self->cmd && self->expect == EXPECT_ACK)
            {
              finish (dev, NULL, 0, NULL);
              return TRUE;
            }
          return FALSE; /* ACK before the reply: keep reading */
        }

      if (cmd == self->cmd &&
          (self->expect == EXPECT_REPLY || self->expect == EXPECT_ACK))
        {
          if (self->expect == EXPECT_REPLY)
            fp_dbg ("reply for 0x%02x (%zu bytes)", cmd, blen);
          finish (dev, body, blen, NULL);
          return TRUE;
        }

      fp_dbg ("ignoring message 0x%02x while waiting for 0x%02x", cmd, self->cmd);
      return FALSE;
    }

  if (self->expect == EXPECT_PACK && flags == self->expect_flags)
    {
      finish (dev, p, len, NULL);
      return TRUE;
    }

  fp_dbg ("ignoring pack with flags 0x%02x", flags);
  return FALSE;
}

static void
read_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data,
         GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (error)
    {
      if (g_error_matches (error, G_USB_DEVICE_ERROR, G_USB_DEVICE_ERROR_TIMED_OUT) &&
          (self->timeout_ok || self->expect == EXPECT_DRAIN))
        {
          g_error_free (error);
          finish (dev, NULL, 0, NULL);
          return;
        }
      finish (dev, NULL, 0, error);
      return;
    }

  g_byte_array_append (self->rx, transfer->buffer, transfer->actual_length);

  while (self->rx->len >= 4)
    {
      guint8 flags = self->rx->data[0];
      gsize len = self->rx->data[1] | (self->rx->data[2] << 8);

      if (((self->rx->data[0] + self->rx->data[1] + self->rx->data[2]) & 0xff) !=
          self->rx->data[3])
        {
          fp_warn ("bad pack header checksum, dropping %u bytes", self->rx->len);
          g_byte_array_set_size (self->rx, 0);
          break;
        }
      if (self->rx->len < 4 + len)
        break; /* need more data */

      g_autofree guint8 *pack = g_memdup2 (self->rx->data + 4, len);
      g_byte_array_remove_range (self->rx, 0, self->rx->len); /* rest is padding */

      if (handle_pack (dev, flags, pack, len))
        return;
    }

  read_next (dev);
}

static void
read_next (FpDevice *dev)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  FpiUsbTransfer *t = fpi_usb_transfer_new (dev);

  t->short_is_error = FALSE;
  fpi_usb_transfer_fill_bulk (t, G532_EP_IN, G532_RX_SIZE);
  fpi_usb_transfer_submit (t, self->timeout_ms, fpi_device_get_cancellable (dev), read_cb, NULL);
}

static void
write_cb (FpiUsbTransfer *transfer, FpDevice *dev, gpointer user_data,
          GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (error)
    {
      finish (dev, NULL, 0, error);
      return;
    }
  if (self->expect == EXPECT_NONE)
    {
      finish (dev, NULL, 0, NULL);
      return;
    }
  read_next (dev);
}

static void
transact (FpDevice *dev, guint8 flags, guint8 cmd, const guint8 *payload,
          gsize len, ExpectKind expect, guint8 expect_flags, guint timeout_ms,
          void (*cb)(FpDevice *, const guint8 *, gsize, GError *))
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  g_autofree guint8 *proto = NULL;
  const guint8 *body = payload;
  gsize body_len = len, pack_len;
  guint8 *pack;
  FpiUsbTransfer *t;

  g_assert (self->cb == NULL);
  self->cmd = cmd;
  self->expect = expect;
  self->expect_flags = expect_flags;
  self->timeout_ms = timeout_ms;
  self->timeout_ok = (cmd == CMD_NOP && flags == FLAGS_PROTO);
  self->cb = cb;
  g_byte_array_set_size (self->rx, 0);

  if (expect == EXPECT_DRAIN)
    {
      read_next (dev);
      return;
    }

  if (flags == FLAGS_PROTO)
    {
      proto = encode_protocol (cmd, payload, len, &body_len);
      body = proto;
    }
  pack = encode_pack (flags, body, body_len, &pack_len);

  t = fpi_usb_transfer_new (dev);
  fpi_usb_transfer_fill_bulk_full (t, G532_EP_OUT, pack, pack_len, g_free);
  fpi_usb_transfer_submit (t, G532_TIMEOUT, fpi_device_get_cancellable (dev), write_cb, NULL);
}

#define CMD(dev, cmd, pl, len, expect, cb) \
  transact (dev, FLAGS_PROTO, cmd, pl, len, expect, 0, G532_TIMEOUT, cb)

/* Generic "advance the SSM" callback. */
static void
next_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (error)
    fpi_ssm_mark_failed (self->ssm, error);
  else
    fpi_ssm_next_state (self->ssm);
}

/* ------------------------------------------------------------------------ */
/* TLS (in memory; the sensor is the TLS client, we are the PSK server)     */

static unsigned int
psk_server_cb (SSL *ssl, const char *identity, unsigned char *psk,
               unsigned int max_psk_len)
{
  if (max_psk_len < 32)
    return 0;
  memset (psk, 0, 32); /* the open-source all-zero PSK */
  return 32;
}

static void
tls_free (FpiDeviceGoodix532d *self)
{
  g_clear_pointer (&self->ssl, SSL_free); /* frees the BIOs too */
  g_clear_pointer (&self->ctx, SSL_CTX_free);
  self->rbio = self->wbio = NULL;
}

static gboolean
tls_new (FpiDeviceGoodix532d *self, GError **error)
{
  tls_free (self);
  self->ctx = SSL_CTX_new (TLS_server_method ());
  if (!self->ctx ||
      !SSL_CTX_set_max_proto_version (self->ctx, TLS1_2_VERSION) ||
      !SSL_CTX_set_cipher_list (self->ctx, "PSK:@SECLEVEL=0"))
    {
      g_set_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_GENERAL,
                   "could not set up TLS context");
      return FALSE;
    }
  SSL_CTX_set_psk_server_callback (self->ctx, psk_server_cb);
  self->ssl = SSL_new (self->ctx);
  self->rbio = BIO_new (BIO_s_mem ());
  self->wbio = BIO_new (BIO_s_mem ());
  SSL_set_bio (self->ssl, self->rbio, self->wbio);
  SSL_set_accept_state (self->ssl);
  return TRUE;
}

/* Feed bytes from the sensor; drive the handshake if not done yet. */
static gboolean
tls_feed (FpiDeviceGoodix532d *self, const guint8 *data, gsize len, GError **error)
{
  BIO_write (self->rbio, data, len);
  if (!SSL_is_init_finished (self->ssl))
    {
      int r = SSL_do_handshake (self->ssl);

      if (r != 1)
        {
          int e = SSL_get_error (self->ssl, r);

          if (e != SSL_ERROR_WANT_READ)
            {
              char buf[256];

              ERR_error_string_n (ERR_get_error (), buf, sizeof buf);
              g_set_error (error, FP_DEVICE_ERROR, FP_DEVICE_ERROR_PROTO,
                           "TLS handshake failed: %s", buf);
              return FALSE;
            }
        }
      else
        {
          fp_info ("TLS established: %s", SSL_get_cipher_name (self->ssl));
        }
    }
  return TRUE;
}

static guint8 *
tls_take_output (FpiDeviceGoodix532d *self, gsize *len)
{
  gsize pending = BIO_ctrl_pending (self->wbio);
  guint8 *buf = g_malloc (pending ? pending : 1);

  *len = pending ? BIO_read (self->wbio, buf, pending) : 0;
  return buf;
}

/* ------------------------------------------------------------------------ */
/* Activation                                                               */

enum {
  ACT_DRAIN,
  ACT_NOP,
  ACT_FIRMWARE,
  ACT_PSK,
  ACT_RESET,
  ACT_READ_CHIP_ID,
  ACT_OTP,
  ACT_TLS_REQUEST,
  ACT_TLS_SEND_FLIGHT,
  ACT_TLS_READ,
  ACT_TLS_SEND_FINISH,
  ACT_TLS_SETTLE,
  ACT_UPLOAD_CONFIG,
  ACT_NUM,
};

static void
fail_ssm (FpiDeviceGoodix532d *self, const char *msg)
{
  fpi_ssm_mark_failed (self->ssm,
                       fpi_device_error_new_msg (FP_DEVICE_ERROR_PROTO, "%s", msg));
}

static void
firmware_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  g_autofree gchar *fw = NULL;

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);
  fw = g_strndup ((const gchar *) data, len);
  fp_info ("firmware: %s", fw);
  if (g_strcmp0 (fw, G532_FIRMWARE) != 0)
    return fail_ssm (self, "unexpected sensor firmware; not touching it");
  fpi_ssm_next_state (self->ssm);
}

static void
psk_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  guint32 flags, plen;

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);
  if (len < 9 || data[0] != 0x00)
    return fail_ssm (self, "could not read sensor key hash");
  flags = data[1] | data[2] << 8 | data[3] << 16 | (guint32) data[4] << 24;
  plen = data[5] | data[6] << 8 | data[7] << 16 | (guint32) data[8] << 24;
  if (flags != G532_PSK_FLAGS || plen != sizeof goodix532d_pmk_hash ||
      len < 9 + plen || memcmp (data + 9, goodix532d_pmk_hash, plen) != 0)
    return fail_ssm (self, "sensor is not provisioned with the open-source key");
  fpi_ssm_next_state (self->ssm);
}

static void
reset_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);
  if (len < 1 || data[0] != 0x01)
    return fail_ssm (self, "sensor reset failed");
  fpi_ssm_next_state (self->ssm);
}

static void
put_dacs (guint8 *out, const guint8 v[4], guint8 high)
{
  for (int i = 0; i < 4; i++)
    {
      out[2 * i] = v[i];
      out[2 * i + 1] = high;
    }
}

static void
otp_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);
  if (len < 47)
    return fail_ssm (self, "OTP too short");

  /* see header comment: per-chip DACs live in OTP bytes 41..46 */
  const guint8 frame[4] = { data[42], data[41], data[42], data[43] };
  const guint8 finger[4] = { data[45], data[44], data[45], data[46] };

  put_dacs (self->dac, frame, 0x01);
  put_dacs (self->dac_finger, finger, 0x00);
  fp_dbg ("DACs frame %02x %02x %02x %02x, finger %02x %02x %02x %02x",
          frame[0], frame[1], frame[2], frame[3],
          finger[0], finger[1], finger[2], finger[3]);
  fpi_ssm_next_state (self->ssm);
}

static void
tls_request_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);
  if (!tls_new (self, &error) || !tls_feed (self, data, len, &error))
    return fpi_ssm_mark_failed (self->ssm, error);
  self->tls_reads = 0;
  fpi_ssm_next_state (self->ssm);
}

static void
tls_read_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);
  if (!tls_feed (self, data, len, &error))
    return fpi_ssm_mark_failed (self->ssm, error);

  /* the sensor sends ClientKeyExchange, ChangeCipherSpec, Finished */
  if (++self->tls_reads < 3)
    fpi_ssm_jump_to_state (self->ssm, ACT_TLS_READ);
  else if (!SSL_is_init_finished (self->ssl))
    fail_ssm (self, "TLS handshake did not complete");
  else
    fpi_ssm_next_state (self->ssm);
}

static void
config_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);
  if (len < 1 || data[0] != 0x01)
    return fail_ssm (self, "config upload rejected");
  fpi_ssm_next_state (self->ssm);
}

static void
activate_run (FpiSsm *ssm, FpDevice *dev)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  static const guint8 zero2[] = { 0x00, 0x00 };
  static const guint8 nop[] = { 0x00, 0x00, 0x00, 0x00 };
  static const guint8 reset[] = { 0x05, 20 };       /* reset sensor, 20 ms */
  static const guint8 chip_id[] = { 0x00, 0x00, 0x00, 0x04 };
  guint8 psk[16] = { 32, 0, 0, 0, 0, 0, 0, 0,
                     0x01, 0x00, 0x02, 0xbb, 0, 0, 0, 0 };
  g_autofree guint8 *out = NULL;
  gsize out_len;

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case ACT_DRAIN:
      transact (dev, 0, 0, NULL, 0, EXPECT_DRAIN, 0, 100, next_cb);
      break;

    case ACT_NOP:
      transact (dev, FLAGS_PROTO, CMD_NOP, nop, sizeof nop, EXPECT_ACK, 0, 100, next_cb);
      break;

    case ACT_FIRMWARE:
      CMD (dev, CMD_FW_VERSION, zero2, sizeof zero2, EXPECT_REPLY, firmware_cb);
      break;

    case ACT_PSK:
      CMD (dev, CMD_PSK_READ, psk, sizeof psk, EXPECT_REPLY, psk_cb);
      break;

    case ACT_RESET:
      CMD (dev, CMD_RESET, reset, sizeof reset, EXPECT_REPLY, reset_cb);
      break;

    case ACT_READ_CHIP_ID:
      CMD (dev, CMD_READ_REG, chip_id, sizeof chip_id, EXPECT_REPLY, next_cb);
      break;

    case ACT_OTP:
      CMD (dev, CMD_READ_OTP, zero2, sizeof zero2, EXPECT_REPLY, otp_cb);
      break;

    case ACT_TLS_REQUEST:
      transact (dev, FLAGS_PROTO, CMD_TLS_REQUEST, zero2, sizeof zero2,
                EXPECT_PACK, FLAGS_TLS, G532_TIMEOUT, tls_request_cb);
      break;

    case ACT_TLS_SEND_FLIGHT:
    case ACT_TLS_SEND_FINISH:
      out = tls_take_output (self, &out_len);
      transact (dev, FLAGS_TLS, 0, out, out_len, EXPECT_NONE, 0, G532_TIMEOUT, next_cb);
      break;

    case ACT_TLS_READ:
      self->cmd = 0;
      self->expect = EXPECT_PACK;
      self->expect_flags = FLAGS_TLS;
      self->timeout_ms = G532_TIMEOUT;
      self->timeout_ok = FALSE;
      self->cb = tls_read_cb;
      read_next (dev);
      break;

    case ACT_TLS_SETTLE:
      fpi_ssm_next_state_delayed (ssm, 10);
      break;

    case ACT_UPLOAD_CONFIG:
      CMD (dev, CMD_UPLOAD_CONFIG, goodix532d_config, sizeof goodix532d_config,
           EXPECT_REPLY, config_cb);
      break;
    }
}

static void
activate_done (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  self->ssm = NULL;
  if (error)
    {
      fp_warn ("sensor setup failed: %s", error->message);
      tls_free (self);
      g_usb_device_release_interface (fpi_device_get_usb_device (dev),
                                      G532_IFACE, 0, NULL);
    }
  fpi_device_open_complete (dev, error);
}

/* ------------------------------------------------------------------------ */
/* Image processing                                                         */

static void
decode_frame (const guint8 *raw, guint16 *pix)
{
  for (int i = 0, o = 0; i < G532_FRAME_BYTES; i += 6)
    {
      const guint8 *c = raw + i;

      pix[o++] = ((c[0] & 0xf) << 8) + c[1];
      pix[o++] = (c[3] << 4) + (c[0] >> 4);
      pix[o++] = ((c[5] & 0xf) << 8) + c[2];
      pix[o++] = (c[4] << 4) + (c[5] >> 4);
    }
}

/* Local contrast normalisation: subtract a box-blurred copy (removes the
 * uneven sensor background), then stretch to 8 bits. Ridges come out dark. */
static FpImage *
process_frame (const guint16 *raw, const guint16 *bg)
{
  const int W = G532_CROP_W, H = G532_CROP_H, R = 4;
  g_autofree double *pix = g_new (double, W * H);
  g_autofree double *integ = g_new0 (double, (W + 1) * (H + 1));
  g_autofree double *diff = g_new (double, W * H);
  double sum = 0, sq = 0, sd;
  FpImage *img, *scaled;

  /* background-subtract (removes fixed pattern noise) and crop dead border */
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      {
        int i = (y + G532_CROP_Y) * G532_SENSOR_W + (x + G532_CROP_X);

        pix[y * W + x] = (double) raw[i] - (double) bg[i];
      }

  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      integ[(y + 1) * (W + 1) + x + 1] = pix[y * W + x] +
                                         integ[y * (W + 1) + x + 1] +
                                         integ[(y + 1) * (W + 1) + x] -
                                         integ[y * (W + 1) + x];

  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++)
      {
        int x0 = MAX (0, x - R), x1 = MIN (W, x + R + 1);
        int y0 = MAX (0, y - R), y1 = MIN (H, y + R + 1);
        double area = (x1 - x0) * (y1 - y0);
        double mean = (integ[y1 * (W + 1) + x1] - integ[y0 * (W + 1) + x1] -
                       integ[y1 * (W + 1) + x0] + integ[y0 * (W + 1) + x0]) / area;
        double d = pix[y * W + x] - mean;

        diff[y * W + x] = d;
        sum += d;
        sq += d * d;
      }

  sd = sqrt (MAX (1e-9, sq / (W * H) - (sum / (W * H)) * (sum / (W * H))));

  img = fp_image_new (W, H);
  for (int i = 0; i < W * H; i++)
    {
      double v = 128.0 + diff[i] * 127.0 / (2.5 * sd);

      img->data[i] = (guint8) CLAMP (v, 0, 255);
    }

  scaled = fpi_image_resize (img, G532_SCALE, G532_SCALE);
  g_object_unref (img);
  return scaled;
}

static void
dump_pgm (const char *tag, const guint8 *data, int w, int h)
{
  const char *dir = g_getenv ("GOODIX532D_DUMP_DIR");
  static int n = 0;
  g_autofree gchar *path = NULL;
  FILE *f;

  if (!dir)
    return;
  path = g_strdup_printf ("%s/%s-%03d.pgm", dir, tag, n++);
  f = fopen (path, "wb");
  if (!f)
    return;
  fprintf (f, "P5\n%d %d\n255\n", w, h);
  fwrite (data, 1, w * h, f);
  fclose (f);
}

/* ------------------------------------------------------------------------ */
/* Scan: wait for the previous finger to lift, wait for finger, capture.     */
/* The result is reported as soon as the image is taken; lift detection     */
/* happens at the start of the next scan (the FDT base needs a bare sensor). */

enum {
  SCAN_LIFT_0,
  SCAN_LIFT_1,
  SCAN_FDT_MODE_0,
  SCAN_FDT_MODE_1,
  SCAN_BG_REG,
  SCAN_BG_IMAGE,
  SCAN_BG_REG_DONE,
  SCAN_SLEEP,
  SCAN_QUERY_MCU,
  SCAN_FDT_DOWN_0,
  SCAN_FDT_DOWN_1,
  SCAN_FDT_MODE_2,
  SCAN_FDT_MODE_3,
  SCAN_REG_IMAGE,
  SCAN_GET_IMAGE,
  SCAN_REG_DONE,
  SCAN_NUM,
};

static double
fdt_mean (const guint8 *reply, gsize len)
{
  double s = 0;

  if (len < 20)
    return -1;
  for (int i = 0; i < 8; i++)
    s += reply[4 + 2 * i] | (reply[5 + 2 * i] << 8);
  return s / 8;
}

static void
fdt_base_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);
  if (len < 20)
    return fail_ssm (self, "short FDT reply");

  for (int i = 0; i < 8; i++)
    {
      guint16 v = data[4 + 2 * i] | (data[5 + 2 * i] << 8);
      guint16 b = (((v & 0xfffe) * 0x80) | (v >> 1)) & 0xffff;

      self->fdt_base[2 * i] = b & 0xff;
      self->fdt_base[2 * i + 1] = b >> 8;
    }
  self->fdt_ref_mean = fdt_mean (data, len);
  fp_dbg ("FDT reference mean %.1f", self->fdt_ref_mean);
  fpi_ssm_next_state (self->ssm);
}

static void
fdt_down_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);
  self->fdt_down_mean = fdt_mean (data, len);
  self->have_ref = TRUE;
  fp_dbg ("finger down, FDT mean %.1f", self->fdt_down_mean);
  fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_PRESENT,
                                           FP_FINGER_STATUS_NONE);
  fpi_ssm_next_state (self->ssm);
}

static gboolean
decrypt_frame (FpiDeviceGoodix532d *self, const guint8 *data, gsize len,
               guint16 *pix)
{
  guint8 plain[G532_FRAME_PLAIN];
  int got = 0;

  if (len <= 9)
    return FALSE;
  BIO_write (self->rbio, data + 9, len - 9);
  while (got < G532_FRAME_PLAIN)
    {
      int r = SSL_read (self->ssl, plain + got, G532_FRAME_PLAIN - got);

      if (r <= 0)
        break;
      got += r;
    }
  if (got < G532_FRAME_BYTES)
    {
      fp_warn ("decrypted image too short: %d bytes", got);
      return FALSE;
    }
  decode_frame (plain, pix);
  return TRUE;
}

static void
bg_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);
  if (!decrypt_frame (self, data, len, self->bg))
    return fail_ssm (self, "could not decrypt background frame");
  fpi_ssm_next_state (self->ssm);
}

static void
image_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  guint16 pix[G532_SENSOR_W * G532_SENSOR_H];
  FpImage *img;

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);
  if (!decrypt_frame (self, data, len, pix))
    return fail_ssm (self, "could not decrypt image");

  img = process_frame (pix, self->bg);
  dump_pgm ("finger", img->data, img->width, img->height);
  g_clear_object (&self->last_image);
  self->last_image = img;
  fpi_ssm_next_state (self->ssm);
}

static void
lift_cb (FpDevice *dev, const guint8 *data, gsize len, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  double m, threshold;

  if (error)
    return fpi_ssm_mark_failed (self->ssm, error);

  m = fdt_mean (data, len);
  /* finger off once readings recover most of the way to the reference */
  threshold = self->fdt_ref_mean - (self->fdt_ref_mean - self->fdt_down_mean) / 3;
  /* A steady reading for ~1.5 s that is above the level that triggered
   * "finger down" also counts: a pressed finger reads far below that level,
   * while after a light touch the bare-sensor reading may settle a little
   * under the reference and would otherwise never pass the threshold. */
  self->lift_polls++;
  if (fabs (m - self->lift_prev) <= 3.0)
    self->lift_stable++;
  else
    self->lift_stable = 0;
  self->lift_prev = m;
  fp_dbg ("waiting for finger off: mean %.1f, threshold %.1f, down %.1f, stable %u",
          m, threshold, self->fdt_down_mean, self->lift_stable);
  if (m >= threshold ||
      (self->lift_stable >= 10 && m > self->fdt_down_mean + 5))
    {
      fpi_device_report_finger_status_changes (dev, FP_FINGER_STATUS_NONE,
                                               FP_FINGER_STATUS_PRESENT);
      fpi_ssm_jump_to_state (self->ssm, SCAN_FDT_MODE_0);
      return;
    }
  fpi_ssm_jump_to_state_delayed (self->ssm, SCAN_LIFT_0, 100);
}

static void
fdt_payload (FpiDeviceGoodix532d *self, guint8 op, gboolean use_base,
             guint8 flag, guint8 out[27])
{
  out[0] = op;
  out[1] = 0x01;
  memcpy (out + 2, self->dac, 8);
  if (use_base)
    memcpy (out + 10, self->fdt_base, 16);
  else
    memset (out + 10, 0, 16);
  out[26] = flag;
}

static void
scan_run (FpiSsm *ssm, FpDevice *dev)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  static const guint8 sleep_pl[] = { 0x01, 0x00 };
  static const guint8 query_pl[] = { 0x01, 0x01, 0x01 };
  static const guint8 reg_image[] = { 0x00, 0x2c, 0x02, 0x05, 0x03 };
  static const guint8 reg_done[] = { 0x00, 0x2c, 0x02, 0x0a, 0x02 };
  static const guint8 reg_bg[] = { 0x00, 0x2c, 0x02, 0x0a, 0x03 };
  guint8 pl[27];
  guint8 img_pl[10];

  switch (fpi_ssm_get_cur_state (ssm))
    {
    case SCAN_LIFT_0:
      if (!self->have_ref)
        {
          fpi_ssm_jump_to_state (ssm, SCAN_FDT_MODE_0);
          break;
        }
      fdt_payload (self, 0x0d, TRUE, 0, pl);
      CMD (dev, CMD_FDT_MODE, pl, sizeof pl, EXPECT_ACK, next_cb);
      break;

    case SCAN_LIFT_1:
      fdt_payload (self, 0x0d, TRUE, 1, pl);
      CMD (dev, CMD_FDT_MODE, pl, sizeof pl, EXPECT_REPLY, lift_cb);
      break;

    case SCAN_FDT_MODE_0:
      fdt_payload (self, 0x0d, FALSE, 0, pl);
      CMD (dev, CMD_FDT_MODE, pl, sizeof pl, EXPECT_ACK, next_cb);
      break;

    case SCAN_FDT_MODE_1:
      fdt_payload (self, 0x0d, FALSE, 1, pl);
      CMD (dev, CMD_FDT_MODE, pl, sizeof pl, EXPECT_REPLY, fdt_base_cb);
      break;

    case SCAN_BG_REG:
      CMD (dev, CMD_WRITE_REG, reg_bg, sizeof reg_bg, EXPECT_ACK, next_cb);
      break;

    case SCAN_BG_IMAGE:
      /* empty-sensor frame, same settings as tune.py's clear-3 */
      img_pl[0] = 0x81;
      img_pl[1] = 0x03;
      memcpy (img_pl + 2, self->dac, 8);
      transact (dev, FLAGS_PROTO, CMD_GET_IMAGE, img_pl, sizeof img_pl,
                EXPECT_PACK, FLAGS_TLS_DATA, 3000, bg_cb);
      break;

    case SCAN_BG_REG_DONE:
      CMD (dev, CMD_WRITE_REG, reg_done, sizeof reg_done, EXPECT_ACK, next_cb);
      break;

    case SCAN_SLEEP:
      CMD (dev, CMD_SLEEP, sleep_pl, sizeof sleep_pl, EXPECT_ACK, next_cb);
      break;

    case SCAN_QUERY_MCU:
      CMD (dev, CMD_QUERY_MCU, query_pl, sizeof query_pl, EXPECT_ACK, next_cb);
      break;

    case SCAN_FDT_DOWN_0:
      fdt_payload (self, 0x8c, TRUE, 0, pl);
      CMD (dev, CMD_FDT_DOWN, pl, sizeof pl, EXPECT_ACK, next_cb);
      break;

    case SCAN_FDT_DOWN_1:
      fdt_payload (self, 0x8c, TRUE, 1, pl);
      /* no timeout: waits for a finger, cancelled on deactivate */
      transact (dev, FLAGS_PROTO, CMD_FDT_DOWN, pl, sizeof pl, EXPECT_REPLY, 0, 0,
                fdt_down_cb);
      break;

    case SCAN_FDT_MODE_2:
      fdt_payload (self, 0x0d, TRUE, 0, pl);
      CMD (dev, CMD_FDT_MODE, pl, sizeof pl, EXPECT_ACK, next_cb);
      break;

    case SCAN_FDT_MODE_3:
      fdt_payload (self, 0x0d, TRUE, 1, pl);
      CMD (dev, CMD_FDT_MODE, pl, sizeof pl, EXPECT_REPLY, next_cb);
      break;

    case SCAN_REG_IMAGE:
      CMD (dev, CMD_WRITE_REG, reg_image, sizeof reg_image, EXPECT_ACK, next_cb);
      break;

    case SCAN_GET_IMAGE:
      img_pl[0] = 0x41;
      img_pl[1] = 0x03;
      memcpy (img_pl + 2, self->dac_finger, 8);
      transact (dev, FLAGS_PROTO, CMD_GET_IMAGE, img_pl, sizeof img_pl,
                EXPECT_PACK, FLAGS_TLS_DATA, 3000, image_cb);
      break;

    case SCAN_REG_DONE:
      CMD (dev, CMD_WRITE_REG, reg_done, sizeof reg_done, EXPECT_ACK, next_cb);
      break;

    }
}

/* ------------------------------------------------------------------------ */
/* Matching (sigfm: SIFT keypoints + geometric consistency)                 */

static int
match_threshold (void)
{
  const char *env = g_getenv ("GOODIX532D_THRESHOLD");
  int t = env ? atoi (env) : 0;

  return t > 0 ? t : G532_DEFAULT_THRESHOLD;
}

static SigfmImgInfo *
extract_info (FpImage *img)
{
  gsize len;
  const guchar *data = fp_image_get_data (img, &len);

  return sigfm_extract (data, fp_image_get_width (img), fp_image_get_height (img));
}

/* print data: (u version, aay blobs) */
static GVariant *
blobs_to_variant (GPtrArray *blobs)
{
  GVariantBuilder b;

  g_variant_builder_init (&b, G_VARIANT_TYPE ("aay"));
  for (guint i = 0; i < blobs->len; i++)
    {
      gsize n;
      const guint8 *d = g_bytes_get_data (blobs->pdata[i], &n);

      g_variant_builder_add_value (&b, g_variant_new_fixed_array (G_VARIANT_TYPE_BYTE,
                                                                  d, n, 1));
    }
  return g_variant_new ("(u@aay)", G532_PRINT_VERSION, g_variant_builder_end (&b));
}

/* Best score of probe against all touches stored in print; -1 on bad data. */
static int
score_print (FpPrint *print, SigfmImgInfo *probe)
{
  g_autoptr(GVariant) data = NULL;
  g_autoptr(GVariant) arr = NULL;
  guint32 version;
  int best = -1;

  g_object_get (print, "fpi-data", &data, NULL);
  if (!data || !g_variant_is_of_type (data, G_VARIANT_TYPE ("(uaay)")))
    return -1;
  g_variant_get (data, "(u@aay)", &version, &arr);
  if (version != G532_PRINT_VERSION)
    return -1;

  for (gsize i = 0; i < g_variant_n_children (arr); i++)
    {
      g_autoptr(GVariant) child = g_variant_get_child_value (arr, i);
      gsize n;
      const guint8 *d = g_variant_get_fixed_array (child, &n, 1);
      SigfmImgInfo *tmpl = sigfm_deserialize_binary (d, n);
      int score;

      if (!tmpl)
        continue;
      score = sigfm_match_score (probe, tmpl);
      sigfm_free_info (tmpl);
      best = MAX (best, score);
    }
  return best;
}

/* ------------------------------------------------------------------------ */
/* Actions                                                                  */

static void start_scan (FpiDeviceGoodix532d *self);

static void
handle_enroll (FpiDeviceGoodix532d *self, SigfmImgInfo *info)
{
  FpDevice *dev = FP_DEVICE (self);
  int stages = fp_device_get_nr_enroll_stages (dev);
  int outlen;
  unsigned char *blob;
  FpPrint *print;

  blob = sigfm_serialize_binary (info, &outlen);
  g_ptr_array_add (self->enroll_blobs, g_bytes_new (blob, outlen));
  free (blob);
  fpi_device_enroll_progress (dev, self->enroll_blobs->len, NULL, NULL);

  if ((int) self->enroll_blobs->len < stages)
    {
      start_scan (self);
      return;
    }

  fpi_device_get_enroll_data (dev, &print);
  fpi_print_set_type (print, FPI_PRINT_RAW);
  fpi_print_set_device_stored (print, FALSE);
  g_object_set (print, "fpi-data", blobs_to_variant (self->enroll_blobs), NULL);
  g_ptr_array_set_size (self->enroll_blobs, 0);
  fpi_device_enroll_complete (dev, g_object_ref (print), NULL);
}

static void
handle_verify (FpiDeviceGoodix532d *self, SigfmImgInfo *info)
{
  FpDevice *dev = FP_DEVICE (self);
  FpPrint *tmpl;
  int score, threshold = match_threshold ();

  fpi_device_get_verify_data (dev, &tmpl);
  score = score_print (tmpl, info);
  fp_info ("verify score %d (threshold %d)", score, threshold);
  if (score < 0)
    {
      fpi_device_verify_complete (dev, fpi_device_error_new_msg (FP_DEVICE_ERROR_DATA_INVALID,
                                                                 "stored print is not readable"));
      return;
    }
  fpi_device_verify_report (dev, score >= threshold ? FPI_MATCH_SUCCESS : FPI_MATCH_FAIL,
                            NULL, NULL);
  fpi_device_verify_complete (dev, NULL);
}

static void
handle_identify (FpiDeviceGoodix532d *self, SigfmImgInfo *info)
{
  FpDevice *dev = FP_DEVICE (self);
  GPtrArray *prints;
  FpPrint *best_print = NULL;
  int best = -1, threshold = match_threshold ();

  fpi_device_get_identify_data (dev, &prints);
  for (guint i = 0; i < prints->len; i++)
    {
      int score = score_print (prints->pdata[i], info);

      fp_info ("identify score[%u] %d (threshold %d)", i, score, threshold);
      if (score > best)
        {
          best = score;
          best_print = prints->pdata[i];
        }
    }
  fpi_device_identify_report (dev, best >= threshold ? best_print : NULL, NULL, NULL);
  fpi_device_identify_complete (dev, NULL);
}

static void
scan_done (FpiSsm *ssm, FpDevice *dev, GError *error)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  FpiDeviceAction action = fpi_device_get_current_action (dev);
  SigfmImgInfo *info;
  int kp;

  self->ssm = NULL;
  if (error)
    {
      g_ptr_array_set_size (self->enroll_blobs, 0);
      fpi_device_action_error (dev, error);
      return;
    }

  if (action == FPI_DEVICE_ACTION_CAPTURE)
    {
      fpi_device_capture_complete (dev, g_steal_pointer (&self->last_image), NULL);
      return;
    }

  info = extract_info (self->last_image);
  kp = sigfm_keypoints_count (info);
  fp_dbg ("keypoints: %d", kp);
  if (kp < G532_MIN_KEYPOINTS || kp > G532_MAX_KEYPOINTS)
    {
      GError *retry = fpi_device_retry_new (FP_DEVICE_RETRY_CENTER_FINGER);

      sigfm_free_info (info);
      if (action == FPI_DEVICE_ACTION_ENROLL)
        {
          fpi_device_enroll_progress (dev, self->enroll_blobs->len, NULL, retry);
          start_scan (self);
        }
      else if (action == FPI_DEVICE_ACTION_VERIFY)
        {
          fpi_device_verify_report (dev, FPI_MATCH_ERROR, NULL, retry);
          fpi_device_verify_complete (dev, NULL);
        }
      else
        {
          fpi_device_identify_report (dev, NULL, NULL, retry);
          fpi_device_identify_complete (dev, NULL);
        }
      return;
    }

  if (action == FPI_DEVICE_ACTION_ENROLL)
    handle_enroll (self, info);
  else if (action == FPI_DEVICE_ACTION_VERIFY)
    handle_verify (self, info);
  else if (action == FPI_DEVICE_ACTION_IDENTIFY)
    handle_identify (self, info);
  sigfm_free_info (info);
}

static void
start_scan (FpiDeviceGoodix532d *self)
{
  FpDevice *dev = FP_DEVICE (self);

  fpi_device_report_finger_status (dev, FP_FINGER_STATUS_NEEDED);
  self->lift_polls = 0;
  self->lift_stable = 0;
  self->lift_prev = -1000;
  self->ssm = fpi_ssm_new (dev, scan_run, SCAN_NUM);
  fpi_ssm_start (self->ssm, scan_done);
}

/* ------------------------------------------------------------------------ */
/* FpDevice vfuncs                                                          */

static void
dev_open (FpDevice *dev)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  GError *error = NULL;

  if (!g_usb_device_claim_interface (fpi_device_get_usb_device (dev),
                                     G532_IFACE, 0, &error))
    {
      fpi_device_open_complete (dev, error);
      return;
    }
  self->have_ref = FALSE;
  self->ssm = fpi_ssm_new (dev, activate_run, ACT_NUM);
  fpi_ssm_start (self->ssm, activate_done);
}

static void
dev_close (FpDevice *dev)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);
  GError *error = NULL;

  tls_free (self);
  g_clear_object (&self->last_image);
  g_usb_device_release_interface (fpi_device_get_usb_device (dev),
                                  G532_IFACE, 0, &error);
  fpi_device_close_complete (dev, error);
}

static void
dev_enroll (FpDevice *dev)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (dev);

  g_ptr_array_set_size (self->enroll_blobs, 0);
  start_scan (self);
}

static void
dev_scan_action (FpDevice *dev)
{
  start_scan (FPI_DEVICE_GOODIX532D (dev));
}

static void
fpi_device_goodix532d_init (FpiDeviceGoodix532d *self)
{
  self->rx = g_byte_array_new ();
  self->enroll_blobs = g_ptr_array_new_with_free_func ((GDestroyNotify) g_bytes_unref);
}

static void
fpi_device_goodix532d_finalize (GObject *object)
{
  FpiDeviceGoodix532d *self = FPI_DEVICE_GOODIX532D (object);

  tls_free (self);
  g_clear_object (&self->last_image);
  g_clear_pointer (&self->enroll_blobs, g_ptr_array_unref);
  g_clear_pointer (&self->rx, g_byte_array_unref);
  G_OBJECT_CLASS (fpi_device_goodix532d_parent_class)->finalize (object);
}

static void
fpi_device_goodix532d_class_init (FpiDeviceGoodix532dClass *klass)
{
  FpDeviceClass *dev_class = FP_DEVICE_CLASS (klass);

  G_OBJECT_CLASS (klass)->finalize = fpi_device_goodix532d_finalize;

  dev_class->id = "goodix532d";
  dev_class->full_name = "Goodix 27c6:532d Fingerprint Sensor (53xd)";
  dev_class->type = FP_DEVICE_TYPE_USB;
  dev_class->id_table = id_table;
  dev_class->scan_type = FP_SCAN_TYPE_PRESS;
  dev_class->nr_enroll_stages = 25;
  if (g_getenv ("GOODIX532D_ENROLL_STAGES"))   /* for testing */
    dev_class->nr_enroll_stages = CLAMP (atoi (g_getenv ("GOODIX532D_ENROLL_STAGES")), 1, 50);
  dev_class->temp_hot_seconds = -1; /* no thermal limit needed */

  dev_class->open = dev_open;
  dev_class->close = dev_close;
  dev_class->enroll = dev_enroll;
  dev_class->verify = dev_scan_action;
  dev_class->identify = dev_scan_action;
  dev_class->capture = dev_scan_action;

  fpi_device_class_auto_initialize_features (dev_class);
}

/* libfprint-tod entry point */
G_MODULE_EXPORT GType
fpi_tod_shared_driver_get_type (void)
{
  return fpi_device_goodix532d_get_type ();
}
