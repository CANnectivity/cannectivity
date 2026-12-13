/*
 * SPDX-FileCopyrightText: Copyright (c) 2022-2026 Henrik Brix Andersen <henrik@brixandersen.dk>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/can.h>
#include <zephyr/drivers/usb/udc.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/usb/usbd.h>

#include <cannectivity/usb/class/gs_usb.h>

LOG_MODULE_REGISTER(gs_usb, CONFIG_USBD_GS_USB_LOG_LEVEL);

#define DT_DRV_COMPAT gs_usb

/* USB class instance state flag bits */
#define GS_USB_STATE_CLASS_ENABLED 0U

struct gs_usb_desc {
	struct usb_if_descriptor if0;
	struct usb_ep_descriptor if0_in_ep;
#ifdef CONFIG_USBD_GS_USB_COMPATIBILITY_MODE
	struct usb_ep_descriptor if0_out1_ep;
#endif /* CONFIG_USBD_GS_USB_COMPATIBILITY_MODE */
	struct usb_ep_descriptor if0_out2_ep;
#if USBD_SUPPORTS_HIGH_SPEED
	struct usb_ep_descriptor if0_hs_in_ep;
#endif /* USBD_SUPPORTS_HIGH_SPEED */
#ifdef CONFIG_USBD_GS_USB_COMPATIBILITY_MODE
	struct usb_ep_descriptor if0_hs_out1_ep;
#endif /* CONFIG_USBD_GS_USB_COMPATIBILITY_MODE */
#if USBD_SUPPORTS_HIGH_SPEED
	struct usb_ep_descriptor if0_hs_out2_ep;
#endif /* USBD_SUPPORTS_HIGH_SPEED */
	const struct usb_desc_header nil_desc;
};

struct gs_usb_config {
	struct gs_usb_desc *desc;
	struct usbd_class_data *c_data;
	const struct usb_desc_header *const *const fs_desc;
	const struct usb_desc_header *const *const hs_desc;
	struct net_buf_pool *pool;
	struct usbd_desc_node *if0_str_desc;
};

struct gs_usb_channel_data {
	struct can_state_change_callback state_change_callback;
	const struct device *dev;
	struct k_sem rx_overflows;
	uint32_t features;
	uint32_t mode;
	uint16_t ch;
	bool started;
	bool busoff;
	/* TX host frames waiting for a free CAN controller TX buffer (TX thread only) */
	sys_slist_t tx_pending;
	size_t tx_pending_count;
	/* Set on channel reset: drop the pending TX host frames */
	atomic_t tx_flush;
};

struct gs_usb_data {
	const struct device *dev;

	struct gs_usb_channel_data channels[CONFIG_USBD_GS_USB_MAX_CHANNELS];
	size_t nchannels;

	struct gs_usb_ops ops;
	void *user_data;

	atomic_t state;
	/* OUT eps (by address) to restart once a buffer is free */
	atomic_t out_pending;
	struct k_work out_work;
#ifdef CONFIG_USBD_GS_USB_TIMESTAMP_SOF
	uint32_t timestamp;
	bool sof_seen;
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP_SOF */

	struct k_sem in_sem;
	struct k_fifo rx_fifo;
	struct k_thread rx_thread;

	struct k_fifo tx_fifo;
	/* Raised when a CAN TX buffer is freed or a channel is reset */
	struct k_poll_signal tx_signal;
	struct k_thread tx_thread;

	K_KERNEL_STACK_MEMBER(rx_stack, CONFIG_USBD_GS_USB_RX_THREAD_STACK_SIZE);
	K_KERNEL_STACK_MEMBER(tx_stack, CONFIG_USBD_GS_USB_TX_THREAD_STACK_SIZE);
};

static int gs_usb_reset_channel(const struct device *dev, uint16_t ch);

static int gs_usb_request_host_format(const struct net_buf *const buf)
{
	struct gs_usb_host_config *hc = (struct gs_usb_host_config *)buf->data;
	uint32_t byte_order;

	if (buf->len != sizeof(*hc)) {
		LOG_ERR("invalid length for host format request (%d)", buf->len);
		return -EINVAL;
	}

	byte_order = sys_le32_to_cpu(hc->byte_order);

	if (byte_order != GS_USB_HOST_FORMAT_LITTLE_ENDIAN) {
		LOG_ERR("unsupported host byte order (0x%08x)", byte_order);
		return -ENOTSUP;
	}

	return 0;
}

static struct net_buf *gs_usb_request_bt_const(struct usbd_class_data *const c_data,
					       const struct usb_setup_packet *const setup)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct gs_usb_data *data = dev->data;
	struct gs_usb_channel_data *channel;
	struct gs_usb_device_bt_const bt_const;
	const struct can_timing *min;
	const struct can_timing *max;
	uint16_t len = setup->wLength;
	uint16_t ch = setup->wValue;
	struct net_buf *buf;
	uint32_t rate;
	int err;

	if (ch >= data->nchannels) {
		LOG_ERR("bt_const request for non-existing channel %u", ch);
		return NULL;
	}

	if (len != sizeof(bt_const)) {
		LOG_ERR("bt_const request with wrong length %u", len);
		return NULL;
	}

	channel = &data->channels[ch];

	err = can_get_core_clock(channel->dev, &rate);
	if (err != 0U) {
		LOG_ERR("failed to get core clock for channel %u (err %d)", ch, err);
		return NULL;
	}

	min = can_get_timing_min(channel->dev);
	max = can_get_timing_max(channel->dev);

	bt_const.feature = sys_cpu_to_le32(channel->features);
	bt_const.fclk_can = sys_cpu_to_le32(rate);
	bt_const.tseg1_min = sys_cpu_to_le32(min->prop_seg + min->phase_seg1);
	bt_const.tseg1_max = sys_cpu_to_le32(max->prop_seg + max->phase_seg1);
	bt_const.tseg2_min = sys_cpu_to_le32(min->phase_seg2);
	bt_const.tseg2_max = sys_cpu_to_le32(max->phase_seg2);
	bt_const.sjw_max = sys_cpu_to_le32(max->sjw);
	bt_const.brp_min = sys_cpu_to_le32(min->prescaler);
	bt_const.brp_max = sys_cpu_to_le32(max->prescaler);
	bt_const.brp_inc = 1U;

	buf = usbd_ep_ctrl_data_in_alloc(usbd_class_get_ctx(c_data), len);
	if (buf == NULL) {
		LOG_ERR("bt_const request failed to allocate buffer");
		return NULL;
	}

	net_buf_add_mem(buf, &bt_const, sizeof(bt_const));

	return buf;
}

static struct net_buf *gs_usb_request_bt_const_ext(struct usbd_class_data *const c_data,
						   const struct usb_setup_packet *const setup)
{
#ifdef CONFIG_CAN_FD_MODE
	const struct device *dev = usbd_class_get_private(c_data);
	struct gs_usb_data *data = dev->data;
	struct gs_usb_channel_data *channel;
	struct gs_usb_device_bt_const_ext bt_const_ext;
	const struct can_timing *min;
	const struct can_timing *max;
	uint16_t len = setup->wLength;
	uint16_t ch = setup->wValue;
	struct net_buf *buf;
	uint32_t rate;
	int err;

	if (ch >= data->nchannels) {
		LOG_ERR("bt_const_ext request for non-existing channel %u", ch);
		return NULL;
	}

	if (len != sizeof(bt_const_ext)) {
		LOG_ERR("bt_const_ext request with wrong length %u", len);
		return NULL;
	}

	channel = &data->channels[ch];

	err = can_get_core_clock(channel->dev, &rate);
	if (err != 0U) {
		LOG_ERR("failed to get core clock for channel %u (err %d)", ch, err);
		return NULL;
	}

	min = can_get_timing_min(channel->dev);
	max = can_get_timing_max(channel->dev);

	bt_const_ext.feature = sys_cpu_to_le32(channel->features);
	bt_const_ext.fclk_can = sys_cpu_to_le32(rate);

	bt_const_ext.tseg1_min = sys_cpu_to_le32(min->prop_seg + min->phase_seg1);
	bt_const_ext.tseg1_max = sys_cpu_to_le32(max->prop_seg + max->phase_seg1);
	bt_const_ext.tseg2_min = sys_cpu_to_le32(min->phase_seg2);
	bt_const_ext.tseg2_max = sys_cpu_to_le32(max->phase_seg2);
	bt_const_ext.sjw_max = sys_cpu_to_le32(max->sjw);
	bt_const_ext.brp_min = sys_cpu_to_le32(min->prescaler);
	bt_const_ext.brp_max = sys_cpu_to_le32(max->prescaler);
	bt_const_ext.brp_inc = 1U;

	min = can_get_timing_data_min(channel->dev);
	max = can_get_timing_data_max(channel->dev);

	if (min == NULL || max == NULL) {
		LOG_ERR("failed to get min/max data phase timing for channel %u", ch);
		return NULL;
	};

	bt_const_ext.dtseg1_min = sys_cpu_to_le32(min->prop_seg + min->phase_seg1);
	bt_const_ext.dtseg1_max = sys_cpu_to_le32(max->prop_seg + max->phase_seg1);
	bt_const_ext.dtseg2_min = sys_cpu_to_le32(min->phase_seg2);
	bt_const_ext.dtseg2_max = sys_cpu_to_le32(max->phase_seg2);
	bt_const_ext.dsjw_max = sys_cpu_to_le32(max->sjw);
	bt_const_ext.dbrp_min = sys_cpu_to_le32(min->prescaler);
	bt_const_ext.dbrp_max = sys_cpu_to_le32(max->prescaler);
	bt_const_ext.dbrp_inc = 1U;

	buf = usbd_ep_ctrl_data_in_alloc(usbd_class_get_ctx(c_data), len);
	if (buf == NULL) {
		LOG_ERR("bt_const_ext request failed to allocate buffer");
		return NULL;
	}

	net_buf_add_mem(buf, &bt_const_ext, sizeof(bt_const_ext));

	return buf;
#else /* CONFIG_CAN_FD_MODE */
	return NULL;
#endif /* !CONFIG_CAN_FD_MODE */
}

static struct net_buf *gs_usb_request_get_termination(struct usbd_class_data *const c_data,
						      const struct usb_setup_packet *const setup)
{
#ifdef CONFIG_USBD_GS_USB_TERMINATION
	const struct device *dev = usbd_class_get_private(c_data);
	struct gs_usb_data *data = dev->data;
	struct gs_usb_device_termination_state ts;
	uint16_t len = setup->wLength;
	uint16_t ch = setup->wValue;
	struct net_buf *buf;
	bool terminated;
	int err;

	if (ch >= data->nchannels) {
		LOG_ERR("get_termination request for non-existing channel %u", ch);
		return NULL;
	}

	if (len != sizeof(ts)) {
		LOG_ERR("get_termination request with wrong length %u", len);
		return NULL;
	}

	if (data->ops.get_termination == NULL) {
		LOG_ERR("get termination not supported");
		return NULL;
	}

	err = data->ops.get_termination(dev, ch, &terminated, data->user_data);
	if (err != 0U) {
		LOG_ERR("failed to get termination state for channel %u (err %d)", ch, err);
		return NULL;
	}

	if (terminated) {
		ts.state = sys_cpu_to_le32(GS_USB_CHANNEL_TERMINATION_STATE_ON);
	} else {
		ts.state = sys_cpu_to_le32(GS_USB_CHANNEL_TERMINATION_STATE_OFF);
	}

	buf = usbd_ep_ctrl_data_in_alloc(usbd_class_get_ctx(c_data), len);
	if (buf == NULL) {
		LOG_ERR("get_termination request failed to allocate buffer");
		return NULL;
	}

	net_buf_add_mem(buf, &ts, sizeof(ts));

	return buf;
#else /* CONFIG_USBD_GS_USB_TERMINATION */
	return NULL;
#endif /* !CONFIG_USBD_GS_USB_TERMINATION */
}

static int gs_usb_request_set_termination(const struct device *dev, uint16_t ch,
					  const struct net_buf *const buf)
{
#ifdef CONFIG_USBD_GS_USB_TERMINATION
	struct gs_usb_data *data = dev->data;
	struct gs_usb_device_termination_state *ts =
		(struct gs_usb_device_termination_state *)buf->data;
	uint32_t state;
	bool terminate;

	if (ch >= data->nchannels) {
		LOG_ERR("set termination request for non-existing channel %u", ch);
		return -EINVAL;
	}

	if (data->ops.set_termination == NULL) {
		LOG_ERR("set termination not supported");
		return -ENOTSUP;
	}

	if (buf->len != sizeof(*ts)) {
		LOG_ERR("invalid length for set termination request (%d)", buf->len);
		return -EINVAL;
	}

	state = sys_le32_to_cpu(ts->state);

	switch (state) {
	case GS_USB_CHANNEL_TERMINATION_STATE_OFF:
		terminate = false;
		break;
	case GS_USB_CHANNEL_TERMINATION_STATE_ON:
		terminate = true;
		break;
	default:
		LOG_ERR("unsupported set termination state %d for channel %u", state, ch);
		return -ENOTSUP;
	}

	return data->ops.set_termination(dev, ch, terminate, data->user_data);
#else /* CONFIG_USBD_GS_USB_TERMINATION */
	return -ENOTSUP;
#endif /* !CONFIG_USBD_GS_USB_TERMINATION */
}

static struct net_buf *gs_usb_request_get_state(struct usbd_class_data *const c_data,
						const struct usb_setup_packet *const setup)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct gs_usb_data *data = dev->data;
	struct gs_usb_channel_data *channel;
	struct gs_usb_device_state ds;
	struct can_bus_err_cnt err_cnt;
	uint16_t len = setup->wLength;
	uint16_t ch = setup->wValue;
	enum can_state state;
	struct net_buf *buf;
	int err;

	if (ch >= data->nchannels) {
		LOG_ERR("get_state request for non-existing channel %u", ch);
		return NULL;
	}

	if (len != sizeof(ds)) {
		LOG_ERR("get_state request with wrong length %u", len);
		return NULL;
	}

	channel = &data->channels[ch];

	err = can_get_state(channel->dev, &state, &err_cnt);
	if (err != 0U) {
		LOG_ERR("failed to get state for channel %u (err %d)", ch, err);
		return NULL;
	}

	ds.rxerr = sys_cpu_to_le32(err_cnt.rx_err_cnt);
	ds.txerr = sys_cpu_to_le32(err_cnt.tx_err_cnt);

	switch (state) {
	case CAN_STATE_ERROR_ACTIVE:
		ds.state = sys_cpu_to_le32(GS_USB_CHANNEL_STATE_ERROR_ACTIVE);
		break;
	case CAN_STATE_ERROR_WARNING:
		ds.state = sys_cpu_to_le32(GS_USB_CHANNEL_STATE_ERROR_WARNING);
		break;
	case CAN_STATE_ERROR_PASSIVE:
		ds.state = sys_cpu_to_le32(GS_USB_CHANNEL_STATE_ERROR_PASSIVE);
		break;
	case CAN_STATE_BUS_OFF:
		ds.state = sys_cpu_to_le32(GS_USB_CHANNEL_STATE_BUS_OFF);
		break;
	case CAN_STATE_STOPPED:
		ds.state = sys_cpu_to_le32(GS_USB_CHANNEL_STATE_STOPPED);
		break;
	default:
		LOG_ERR("unsupported state %d for channel %u", state, ch);
		return NULL;
	}

	buf = usbd_ep_ctrl_data_in_alloc(usbd_class_get_ctx(c_data), len);
	if (buf == NULL) {
		LOG_ERR("get_state request failed to allocate buffer");
		return NULL;
	}

	net_buf_add_mem(buf, &ds, sizeof(ds));

	return buf;
}

static void gs_usb_bittiming_to_can_timing(const struct gs_usb_device_bittiming *dbt,
					   const struct can_timing *min,
					   const struct can_timing *max, struct can_timing *result)
{
	memset(result, 0U, sizeof(*result));

	result->sjw = dbt->sjw;
	result->prop_seg = dbt->prop_seg;
	result->phase_seg1 = dbt->phase_seg1;
	result->phase_seg2 = dbt->phase_seg2;
	result->prescaler = dbt->brp;

	if (result->prop_seg < min->prop_seg) {
		/* Move TQs from phase segment 1 to propagation segment */
		result->phase_seg1 -= (min->prop_seg - result->prop_seg);
		result->prop_seg = min->prop_seg;
	} else if (result->prop_seg > max->prop_seg) {
		/* Move TQs from propagation segment to phase segment 1 */
		result->phase_seg1 += result->prop_seg - max->prop_seg;
		result->prop_seg = max->prop_seg;
	}

	if (result->phase_seg1 < min->phase_seg1) {
		/* Move TQs from propagation segment to phase segment 1 */
		result->prop_seg -= (min->phase_seg1 - result->phase_seg1);
		result->phase_seg1 = min->phase_seg1;
	} else if (result->phase_seg1 > max->phase_seg1) {
		/* Move TQs from phase segment 1 to propagation segment */
		result->prop_seg += result->phase_seg1 - max->phase_seg1;
		result->phase_seg1 = max->phase_seg1;
	}

	LOG_DBG("request: prop_seg %u, phase_seg1 %u, phase_seg2 %u, sjw %u, brp %u", dbt->prop_seg,
		dbt->phase_seg1, dbt->phase_seg2, dbt->sjw, dbt->brp);
	LOG_DBG("result: prop_seg %u, phase_seg1 %u, phase_seg2 %u, sjw %u, brp %u",
		result->prop_seg, result->phase_seg1, result->phase_seg2, result->sjw,
		result->prescaler);
};

static int gs_usb_request_bittiming(const struct device *dev, uint16_t ch,
				    const struct net_buf *const buf)
{
	struct gs_usb_device_bittiming *dbtp = (struct gs_usb_device_bittiming *)buf->data;
	struct gs_usb_device_bittiming dbt;
	struct gs_usb_data *data = dev->data;
	struct gs_usb_channel_data *channel;
	const struct can_timing *min;
	const struct can_timing *max;
	struct can_timing timing;
	int err;

	if (ch >= data->nchannels) {
		LOG_ERR("bittiming request for non-existing channel %u", ch);
		return -EINVAL;
	}

	channel = &data->channels[ch];

	if (buf->len != sizeof(*dbtp)) {
		LOG_ERR("invalid length for bittiming request (%d)", buf->len);
		return -EINVAL;
	}

	if (channel->started) {
		LOG_WRN("cannot change timing for already started channel %u", ch);
		return -EBUSY;
	}

	dbt.prop_seg = sys_le32_to_cpu(dbtp->prop_seg);
	dbt.phase_seg1 = sys_le32_to_cpu(dbtp->phase_seg1);
	dbt.phase_seg2 = sys_le32_to_cpu(dbtp->phase_seg2);
	dbt.sjw = sys_le32_to_cpu(dbtp->sjw);
	dbt.brp = sys_le32_to_cpu(dbtp->brp);

	min = can_get_timing_min(channel->dev);
	max = can_get_timing_max(channel->dev);

	gs_usb_bittiming_to_can_timing(&dbt, min, max, &timing);

	err = can_set_timing(channel->dev, &timing);
	if (err != 0U) {
		LOG_ERR("failed to set timing for channel %u (err %d)", ch, err);
		return err;
	}

	return 0;
}

static int gs_usb_request_data_bittiming(const struct device *dev, uint16_t ch,
					 const struct net_buf *const buf)
{
#ifdef CONFIG_CAN_FD_MODE
	struct gs_usb_device_bittiming *dbtp = (struct gs_usb_device_bittiming *)buf->data;
	struct gs_usb_device_bittiming dbt;
	struct gs_usb_data *data = dev->data;
	struct gs_usb_channel_data *channel;
	const struct can_timing *min;
	const struct can_timing *max;
	struct can_timing timing_data;
	int err;

	if (ch >= data->nchannels) {
		LOG_ERR("data_bittiming request for non-existing channel %u", ch);
		return -EINVAL;
	}

	channel = &data->channels[ch];

	if (buf->len != sizeof(*dbtp)) {
		LOG_ERR("invalid length for data_bittiming request (%d)", buf->len);
		return -EINVAL;
	}

	if (channel->started) {
		LOG_WRN("cannot change data phase timing for already started channel %u", ch);
		return -EBUSY;
	}

	dbt.prop_seg = sys_le32_to_cpu(dbtp->prop_seg);
	dbt.phase_seg1 = sys_le32_to_cpu(dbtp->phase_seg1);
	dbt.phase_seg2 = sys_le32_to_cpu(dbtp->phase_seg2);
	dbt.sjw = sys_le32_to_cpu(dbtp->sjw);
	dbt.brp = sys_le32_to_cpu(dbtp->brp);

	min = can_get_timing_data_min(channel->dev);
	max = can_get_timing_data_max(channel->dev);

	if (min == NULL || max == NULL) {
		LOG_ERR("failed to get min/max data phase timing for channel %u", ch);
		return -ENOTSUP;
	};

	gs_usb_bittiming_to_can_timing(&dbt, min, max, &timing_data);

	err = can_set_timing_data(channel->dev, &timing_data);
	if (err != 0U) {
		LOG_ERR("failed to set data phase timing for channel %u (err %d)", ch, err);
		return err;
	}

	return 0;
#else /* CONFIG_CAN_FD_MODE */
	return -ENOTSUP;
#endif /* !CONFIG_CAN_FD_MODE */
}

static int gs_usb_request_mode(const struct device *dev, uint16_t ch,
			       const struct net_buf *const buf)
{
	struct gs_usb_data *data = dev->data;
	struct gs_usb_channel_data *channel;
	struct gs_usb_device_mode *dm = (struct gs_usb_device_mode *)buf->data;
	can_mode_t mode = CAN_MODE_NORMAL;
	enum gs_usb_event event;
	uint32_t flags;
	int err;

	if (ch >= data->nchannels) {
		LOG_ERR("mode request for non-existing channel %u", ch);
		return -EINVAL;
	}

	if (buf->len != sizeof(*dm)) {
		LOG_ERR("invalid length for mode request (%d)", buf->len);
		return -EINVAL;
	}

	channel = &data->channels[ch];

	switch (sys_le32_to_cpu(dm->mode)) {
	case GS_USB_CHANNEL_MODE_RESET:
		err = gs_usb_reset_channel(dev, ch);
		if (err != 0) {
			return err;
		}
		break;
	case GS_USB_CHANNEL_MODE_START:
		if (channel->started) {
			LOG_WRN("channel %u already started", ch);
			return -EALREADY;
		}

		flags = sys_le32_to_cpu(dm->flags);

		if ((flags & ~(channel->features)) != 0U) {
			LOG_ERR("unsupported flags 0x%08x for channel %u", flags, ch);
			return -ENOTSUP;
		}

		if ((flags & GS_USB_CAN_MODE_LISTEN_ONLY) != 0U) {
			mode |= CAN_MODE_LISTENONLY;
		}

		if ((flags & GS_USB_CAN_MODE_LOOP_BACK) != 0U) {
			mode |= CAN_MODE_LOOPBACK;
		}

		if ((flags & GS_USB_CAN_MODE_TRIPLE_SAMPLE) != 0U) {
			mode |= CAN_MODE_3_SAMPLES;
		}

		if ((flags & GS_USB_CAN_MODE_ONE_SHOT) != 0U) {
			mode |= CAN_MODE_ONE_SHOT;
		}

		if ((flags & GS_USB_CAN_MODE_FD) != 0U) {
			mode |= CAN_MODE_FD;
		}

		err = can_set_mode(channel->dev, mode);
		if (err != 0U) {
			LOG_ERR("failed to set channel %u mode 0x%08x (err %d)", ch, mode, err);
			return err;
		}

		err = can_start(channel->dev);
		if (err != 0U) {
			LOG_ERR("failed to start channel %u (err %d)", ch, err);
			return err;
		}

		channel->mode = flags;
		channel->started = true;
		break;
	default:
		LOG_ERR("unsupported mode %d requested for channel %u",
			sys_le32_to_cpu(dm->mode), ch);
		return -ENOTSUP;
	}

	if (data->ops.event != NULL) {
		event = channel->started ? GS_USB_EVENT_CHANNEL_STARTED :
			GS_USB_EVENT_CHANNEL_STOPPED;
		err = data->ops.event(dev, channel->ch, event, data->user_data);
		if (err != 0) {
			LOG_ERR("failed to report channel %u state change (err %d)", channel->ch,
				err);
		}
	}

	return 0;
}

static int gs_usb_request_identify(const struct device *dev, uint16_t ch,
				   const struct net_buf *const buf)
{
#ifdef CONFIG_USBD_GS_USB_IDENTIFICATION
	struct gs_usb_data *data = dev->data;
	struct gs_usb_identify_mode *im = (struct gs_usb_identify_mode *)buf->data;
	enum gs_usb_event event;
	uint32_t mode;

	if (ch >= data->nchannels) {
		LOG_ERR("identify request for non-existing channel %u", ch);
		return -EINVAL;
	}

	if (buf->len != sizeof(*im)) {
		LOG_ERR("invalid length for identify request (%d)", buf->len);
		return -EINVAL;
	}

	if (data->ops.event == NULL) {
		return -ENOTSUP;
	}

	mode = sys_le32_to_cpu(im->mode);

	switch (mode) {
	case GS_USB_CHANNEL_IDENTIFY_MODE_OFF:
		event = GS_USB_EVENT_CHANNEL_IDENTIFY_OFF;
		break;
	case GS_USB_CHANNEL_IDENTIFY_MODE_ON:
		event = GS_USB_EVENT_CHANNEL_IDENTIFY_ON;
		break;
	default:
		LOG_ERR("unsupported identify mode %d for channel %u", mode, ch);
		return -ENOTSUP;
	}

	return data->ops.event(dev, ch, event, data->user_data);
#else /* CONFIG_USBD_GS_USB_IDENTIFICATION */
	return -ENOTSUP;
#endif /* !CONFIG_USBD_GS_USB_IDENTIFICATION */
}

static struct net_buf *gs_usb_request_device_config(struct usbd_class_data *const c_data,
						    const struct usb_setup_packet *const setup)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct gs_usb_data *data = dev->data;
	struct gs_usb_device_config dc;
	uint16_t len = setup->wLength;
	struct net_buf *buf;

	if (len != sizeof(dc)) {
		LOG_ERR("device_config request with wrong length %u", len);
		return NULL;
	}

	memset(&dc, 0, sizeof(dc));
	dc.nchannels = data->nchannels - 1U; /* 8 bit representing 1 to 256 */
	dc.sw_version = sys_cpu_to_le32(GS_USB_SW_VERSION);
	dc.hw_version = sys_cpu_to_le32(GS_USB_HW_VERSION);

	buf = usbd_ep_ctrl_data_in_alloc(usbd_class_get_ctx(c_data), len);
	if (buf == NULL) {
		LOG_ERR("device_config request failed to allocate buffer");
		return NULL;
	}

	net_buf_add_mem(buf, &dc, sizeof(dc));

	return buf;
}

#ifdef CONFIG_USBD_GS_USB_TIMESTAMP_SOF
static void gs_usb_sof(struct usbd_class_data *const c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct gs_usb_data *data = dev->data;
	int err;

	if (data->ops.timestamp == NULL) {
		return;
	}

	err = data->ops.timestamp(dev, &data->timestamp, data->user_data);
	if (err != 0) {
		LOG_ERR("failed to get current timestamp (err %d)", err);
		return;
	}

	/* Not all USB device controller drivers support SoF events */
	data->sof_seen = true;
}
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP_SOF */

static struct net_buf *gs_usb_request_timestamp(struct usbd_class_data *const c_data,
						const struct usb_setup_packet *const setup)
{
#ifdef CONFIG_USBD_GS_USB_TIMESTAMP
	const struct device *dev = usbd_class_get_private(c_data);
	struct gs_usb_data *data = dev->data;
	uint16_t len = setup->wLength;
	struct net_buf *buf;
	uint32_t timestamp;
	int err;

	if (data->ops.timestamp == NULL) {
		LOG_ERR("timestamp not supported");
		return NULL;
	}

	if (len != sizeof(timestamp)) {
		LOG_ERR("timestamp request with wrong length %u", len);
		return NULL;
	}

#ifdef CONFIG_USBD_GS_USB_TIMESTAMP_SOF
	if (data->sof_seen) {
		timestamp = data->timestamp;
		data->sof_seen = false;
	} else {
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP_SOF */
		err = data->ops.timestamp(dev, &timestamp, data->user_data);
		if (err != 0) {
			LOG_ERR("failed to get current timestamp (err %d)", err);
			return NULL;
		}
#ifdef CONFIG_USBD_GS_USB_TIMESTAMP_SOF
		LOG_WRN_ONCE("USB SoF event not supported, timestamp will be less accurate");
	}
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP_SOF */

	buf = usbd_ep_ctrl_data_in_alloc(usbd_class_get_ctx(c_data), len);
	if (buf == NULL) {
		LOG_ERR("timestamp request failed to allocate buffer");
		return NULL;
	}

	LOG_DBG("timestamp: 0x%08x", timestamp);
	net_buf_add_le32(buf, timestamp);

	return buf;
#else /* CONFIG_USBD_GS_USB_TIMESTAMP */
	return NULL;
#endif /* !CONFIG_USBD_GS_USB_TIMESTAMP */
}

static int gs_usb_control_to_dev(struct usbd_class_data *const c_data,
				 const struct usb_setup_packet *const setup,
				 const struct net_buf *const buf)
{
	const struct device *dev = usbd_class_get_private(c_data);
	uint16_t ch = setup->wValue;
	int err;

	if (setup->wLength && (buf == NULL)) {
		/* Data OUT can be received */
		return 0;
	}

	if (setup->RequestType.recipient != USB_REQTYPE_RECIPIENT_INTERFACE) {
		return -ENOTSUP;
	}

	switch (setup->bRequest) {
	case GS_USB_REQUEST_HOST_FORMAT:
		err = gs_usb_request_host_format(buf);
		break;
	case GS_USB_REQUEST_BITTIMING:
		err = gs_usb_request_bittiming(dev, ch, buf);
		break;
	case GS_USB_REQUEST_MODE:
		err = gs_usb_request_mode(dev, ch, buf);
		break;
	case GS_USB_REQUEST_IDENTIFY:
		err = gs_usb_request_identify(dev, ch, buf);
		break;
	case GS_USB_REQUEST_DATA_BITTIMING:
		err = gs_usb_request_data_bittiming(dev, ch, buf);
		break;
	case GS_USB_REQUEST_SET_USER_ID:
		/* Not supported */
		err = -ENOTSUP;
		break;
	case GS_USB_REQUEST_SET_TERMINATION:
		err = gs_usb_request_set_termination(dev, ch, buf);
		break;
	default:
		LOG_ERR("control_to_dev: bmRequestType 0x%02x bRequest 0x%02x not supported",
			setup->bmRequestType, setup->bRequest);
		err = -ENOTSUP;
		break;
	};

	return err;
}

static struct net_buf *gs_usb_control_to_host(struct usbd_class_data *const c_data,
					      const struct usb_setup_packet *const setup)
{
	struct net_buf *buf = NULL;

	if (setup->RequestType.recipient != USB_REQTYPE_RECIPIENT_INTERFACE) {
		return NULL;
	}

	switch (setup->bRequest) {
	case GS_USB_REQUEST_BERR:
		/* Not supported */
		break;
	case GS_USB_REQUEST_BT_CONST:
		buf = gs_usb_request_bt_const(c_data, setup);
		break;
	case GS_USB_REQUEST_DEVICE_CONFIG:
		buf = gs_usb_request_device_config(c_data, setup);
		break;
	case GS_USB_REQUEST_TIMESTAMP:
		buf = gs_usb_request_timestamp(c_data, setup);
		break;
	case GS_USB_REQUEST_GET_USER_ID:
		/* Not supported */
		break;
	case GS_USB_REQUEST_BT_CONST_EXT:
		buf = gs_usb_request_bt_const_ext(c_data, setup);
		break;
	case GS_USB_REQUEST_GET_TERMINATION:
		buf = gs_usb_request_get_termination(c_data, setup);
		break;
	case GS_USB_REQUEST_GET_STATE:
		buf = gs_usb_request_get_state(c_data, setup);
		break;
	default:
		LOG_ERR("control_to_host: bmRequestType 0x%02x bRequest 0x%02x not supported",
			setup->bmRequestType, setup->bRequest);
		break;
	}

	return buf;
}

static uint8_t gs_usb_get_bulk_in_ep_addr(struct usbd_class_data *const c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	const struct gs_usb_config *config = dev->config;
	struct gs_usb_desc *desc = config->desc;

#if USBD_SUPPORTS_HIGH_SPEED
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);

	if (usbd_bus_speed(uds_ctx) == USBD_SPEED_HS) {
		return desc->if0_hs_in_ep.bEndpointAddress;
	}
#endif /* USBD_SUPPORTS_HIGH_SPEED */

	return desc->if0_in_ep.bEndpointAddress;
}

#ifdef CONFIG_USBD_GS_USB_COMPATIBILITY_MODE
static uint8_t gs_usb_get_bulk_out1_ep_addr(struct usbd_class_data *const c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	const struct gs_usb_config *config = dev->config;
	struct gs_usb_desc *desc = config->desc;

#if USBD_SUPPORTS_HIGH_SPEED
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);

	if (usbd_bus_speed(uds_ctx) == USBD_SPEED_HS) {
		return desc->if0_hs_out1_ep.bEndpointAddress;
	}
#endif /* USBD_SUPPORTS_HIGH_SPEED */

	return desc->if0_out1_ep.bEndpointAddress;
}
#endif /* CONFIG_USBD_GS_USB_COMPATIBILITY_MODE */

static uint8_t gs_usb_get_bulk_out2_ep_addr(struct usbd_class_data *const c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	const struct gs_usb_config *config = dev->config;
	struct gs_usb_desc *desc = config->desc;

#if USBD_SUPPORTS_HIGH_SPEED
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);

	if (usbd_bus_speed(uds_ctx) == USBD_SPEED_HS) {
		return desc->if0_hs_out2_ep.bEndpointAddress;
	}
#endif /* USBD_SUPPORTS_HIGH_SPEED */

	return desc->if0_out2_ep.bEndpointAddress;
}

static struct net_buf *gs_usb_buf_alloc(const struct gs_usb_config *config, uint8_t ep)
{
	struct udc_buf_info *bi;
	struct net_buf *buf = NULL;

	buf = net_buf_alloc_fixed(config->pool, K_NO_WAIT);
	if (buf == NULL) {
		return NULL;
	}

	bi = udc_get_buf_info(buf);
	bi->ep = ep;

	return buf;
}

static void gs_usb_fill_echo_frame_hdr(struct net_buf *buf, uint32_t echo_id, uint8_t channel,
				       uint8_t flags, uint8_t ep)
{
	struct gs_usb_host_frame_hdr hdr = {0};
	struct udc_buf_info *bi;

	__ASSERT_NO_MSG(buf != NULL);

	hdr.echo_id = sys_cpu_to_le32(echo_id);
	hdr.channel = channel;
	hdr.flags = flags;

	net_buf_reset(buf);
	net_buf_add_mem(buf, &hdr, sizeof(hdr));

	bi = udc_get_buf_info(buf);
	memset(bi, 0, sizeof(struct udc_buf_info));
	bi->ep = ep;
}

static int gs_usb_out_start(struct usbd_class_data *const c_data, uint8_t ep)
{
	const struct device *dev = usbd_class_get_private(c_data);
	const struct gs_usb_config *config = dev->config;
	struct gs_usb_data *data = dev->data;
	struct net_buf *buf;
	int ret;

	if (!atomic_test_bit(&data->state, GS_USB_STATE_CLASS_ENABLED)) {
		LOG_ERR("cannot start OUT transfer, class instance not enabled");
		return -EPERM;
	}

	buf = gs_usb_buf_alloc(config, ep);
	if (buf == NULL) {
		/*
		 * Restart once a buffer is freed. Flag first, then try again:
		 * a buffer freed in between is not missed. Whoever clears the
		 * flag restarts the transfer, here or in the work handler.
		 */
		atomic_set_bit(&data->out_pending, ep);
		buf = gs_usb_buf_alloc(config, ep);
		if (buf == NULL) {
			return 0;
		}

		if (!atomic_test_and_clear_bit(&data->out_pending, ep)) {
			net_buf_unref(buf);
			return 0;
		}
	}

	ret = usbd_ep_enqueue(c_data, buf);
	if (ret != 0) {
		LOG_ERR("failed to enqueue buffer for OUT ep 0x%02x (err %d)", ep, ret);
		net_buf_unref(buf);
	}

	return  ret;
}

static void gs_usb_out_work_handler(struct k_work *work)
{
	struct gs_usb_data *data = CONTAINER_OF(work, struct gs_usb_data, out_work);
	const struct gs_usb_config *config = data->dev->config;
	atomic_val_t pending = atomic_clear(&data->out_pending);
	int err;

	while (pending != 0) {
		uint8_t ep = find_lsb_set(pending) - 1U;

		pending &= ~BIT(ep);
		err = gs_usb_out_start(config->c_data, ep);
		if (err != 0) {
			LOG_ERR("failed to restart OUT transfer for ep 0x%02x (err %d)", ep, err);
		}
	}
}

/* Called with every buffer returned to the pool, possibly from ISR context */
static void gs_usb_buf_destroy(struct gs_usb_data *data, struct net_buf *buf)
{
	net_buf_destroy(buf);

	if (atomic_get(&data->out_pending) != 0) {
		k_work_submit(&data->out_work);
	}
}

static void gs_usb_can_state_change_callback_handler(const struct device *can_dev,
						     struct can_state_change_callback *callback,
						     enum can_state state,
						     struct can_bus_err_cnt err_cnt)
{
	struct gs_usb_channel_data *channel = CONTAINER_OF(callback, struct gs_usb_channel_data,
							   state_change_callback);
	struct gs_usb_data *data = CONTAINER_OF(channel, struct gs_usb_data, channels[channel->ch]);
	const struct gs_usb_config *config = data->dev->config;
	uint32_t can_id = GS_USB_CAN_ID_FLAG_ERR;
	struct gs_usb_host_frame_hdr hdr = {0};
	uint8_t payload[8] = {0};
	struct net_buf *buf;
	uint8_t ep;
	int err;

	__ASSERT_NO_MSG(can_dev == channel->dev);

	ep = gs_usb_get_bulk_in_ep_addr(config->c_data);
	buf = gs_usb_buf_alloc(config, ep);
	if (buf == NULL) {
		LOG_ERR("failed to allocate error frame for channel %u", channel->ch);
		k_sem_give(&channel->rx_overflows);
		return;
	}

#ifdef CONFIG_USBD_GS_USB_TIMESTAMP
	uint32_t timestamp = 0U;

	if ((channel->mode & GS_USB_CAN_MODE_HW_TIMESTAMP) != 0U) {
		err = data->ops.timestamp(data->dev, &timestamp, data->user_data);
		if (err != 0) {
			LOG_ERR("failed to get RX timestamp (err %d)", err);
		}
	}
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP */

	hdr.echo_id = GS_USB_HOST_FRAME_ECHO_ID_RX_FRAME;
	hdr.can_dlc = can_bytes_to_dlc(sizeof(payload));
	hdr.channel = channel->ch;

	switch (state) {
	case CAN_STATE_ERROR_ACTIVE:
		can_id |= GS_USB_CAN_ID_FLAG_ERR_CRTL;
		payload[1] |= GS_USB_CAN_ERR_CRTL_ACTIVE;

		if (channel->busoff) {
			can_id |= GS_USB_CAN_ID_FLAG_ERR_RESTARTED;
		}
		break;
	case CAN_STATE_ERROR_WARNING:
		can_id |= GS_USB_CAN_ID_FLAG_ERR_CRTL;
		payload[1] |= GS_USB_CAN_ERR_CRTL_TX_WARNING | GS_USB_CAN_ERR_CRTL_RX_WARNING;
		break;
	case CAN_STATE_ERROR_PASSIVE:
		can_id |= GS_USB_CAN_ID_FLAG_ERR_CRTL;
		payload[1] |= GS_USB_CAN_ERR_CRTL_TX_PASSIVE | GS_USB_CAN_ERR_CRTL_RX_PASSIVE;
		break;
	case CAN_STATE_BUS_OFF:
		can_id |= GS_USB_CAN_ID_FLAG_ERR_BUSOFF;
		break;
	case CAN_STATE_STOPPED:
		/* Not reported */
		net_buf_unref(buf);
		return;
	}

	channel->busoff = (state == CAN_STATE_BUS_OFF);

	can_id |= GS_USB_CAN_ID_FLAG_ERR_CNT;
	payload[6] = err_cnt.tx_err_cnt;
	payload[7] = err_cnt.rx_err_cnt;

	hdr.can_id = sys_cpu_to_le32(can_id);
	net_buf_add_mem(buf, &hdr, sizeof(hdr));
	net_buf_add_mem(buf, &payload, can_dlc_to_bytes(hdr.can_dlc));

#ifdef CONFIG_USBD_GS_USB_TIMESTAMP
	if ((channel->mode & GS_USB_CAN_MODE_HW_TIMESTAMP) != 0U) {
		net_buf_add_le32(buf, timestamp);
	}
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP */

	k_fifo_put(&data->rx_fifo, buf);

	if (data->ops.event != NULL) {
		enum gs_usb_event event;

		if (state == CAN_STATE_ERROR_PASSIVE || state == CAN_STATE_BUS_OFF) {
			event = GS_USB_EVENT_CHANNEL_ERROR_ON;
		} else {
			event = GS_USB_EVENT_CHANNEL_ERROR_OFF;
		}

		err = data->ops.event(data->dev, channel->ch, event, data->user_data);
		if (err != 0) {
			LOG_ERR("state callback for channel %u failed (err %d)", channel->ch, err);
		}
	}
}

static void gs_usb_can_rx_callback(const struct device *can_dev, struct can_frame *frame,
				   void *user_data)
{
	struct gs_usb_channel_data *channel = user_data;
	struct gs_usb_data *data = CONTAINER_OF(channel, struct gs_usb_data, channels[channel->ch]);
	const struct gs_usb_config *config = data->dev->config;
	struct gs_usb_host_frame_hdr hdr = {0};
	struct net_buf *buf;
	uint8_t ep;

	__ASSERT_NO_MSG(can_dev == channel->dev);

#ifdef CONFIG_USBD_GS_USB_TIMESTAMP
	uint32_t timestamp = 0U;
	int err;

	if ((channel->mode & GS_USB_CAN_MODE_HW_TIMESTAMP) != 0U) {
		err = data->ops.timestamp(data->dev, &timestamp, data->user_data);
		if (err != 0) {
			LOG_ERR("failed to get RX timestamp (err %d)", err);
		}
	}
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP */

	ep = gs_usb_get_bulk_in_ep_addr(config->c_data);
	buf = gs_usb_buf_alloc(config, ep);
	if (buf == NULL) {
		LOG_ERR("failed to allocate RX host frame for channel %u", channel->ch);
		k_sem_give(&channel->rx_overflows);
		return;
	}

	hdr.echo_id = GS_USB_HOST_FRAME_ECHO_ID_RX_FRAME;
	hdr.can_id = sys_cpu_to_le32(frame->id);
	hdr.can_dlc = frame->dlc;
	hdr.channel = channel->ch;

	if ((frame->flags & CAN_FRAME_IDE) != 0U) {
		hdr.can_id |= sys_cpu_to_le32(GS_USB_CAN_ID_FLAG_IDE);
	}

	if ((frame->flags & CAN_FRAME_RTR) != 0U) {
		hdr.can_id |= sys_cpu_to_le32(GS_USB_CAN_ID_FLAG_RTR);
	}

	if (IS_ENABLED(CONFIG_CAN_FD_MODE)) {
		if ((frame->flags & CAN_FRAME_FDF) != 0U) {
			hdr.flags |= GS_USB_CAN_FLAG_FD;

			if ((frame->flags & CAN_FRAME_BRS) != 0U) {
				hdr.flags |= GS_USB_CAN_FLAG_BRS;
			}

			if ((frame->flags & CAN_FRAME_ESI) != 0U) {
				hdr.flags |= GS_USB_CAN_FLAG_ESI;
			}
		}
	}

	net_buf_add_mem(buf, &hdr, sizeof(hdr));

	if (IS_ENABLED(CONFIG_CAN_FD_MODE) && ((frame->flags & CAN_FRAME_FDF) != 0U)) {
		net_buf_add_mem(buf, &frame->data, can_dlc_to_bytes(CANFD_MAX_DLC));
	} else {
		net_buf_add_mem(buf, &frame->data, can_dlc_to_bytes(CAN_MAX_DLC));
	}

#ifdef CONFIG_USBD_GS_USB_TIMESTAMP
	if ((channel->mode & GS_USB_CAN_MODE_HW_TIMESTAMP) != 0U) {
		net_buf_add_le32(buf, timestamp);
	}
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP */

	k_fifo_put(&data->rx_fifo, buf);
}

static void gs_usb_rx_thread(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	const struct gs_usb_config *config = dev->config;
	struct gs_usb_data *data = dev->data;
	struct gs_usb_host_frame_hdr *hdr;
	struct gs_usb_channel_data *channel;
	enum gs_usb_event event;
	struct net_buf *buf;
	struct udc_buf_info *bi;
	uint32_t can_id;
	uint16_t ch;
	int err;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		buf = k_fifo_get(&data->rx_fifo, K_FOREVER);

		hdr = (struct gs_usb_host_frame_hdr *)buf->data;
		can_id = hdr->can_id;
		ch = hdr->channel;

		if (hdr->echo_id == GS_USB_HOST_FRAME_ECHO_ID_RX_FRAME) {
			event = GS_USB_EVENT_CHANNEL_ACTIVITY_RX;
		} else {
			event = GS_USB_EVENT_CHANNEL_ACTIVITY_TX;
		}

		__ASSERT_NO_MSG(ch < data->nchannels);
		channel = &data->channels[ch];

		if (k_sem_take(&channel->rx_overflows, K_NO_WAIT) == 0) {
			hdr->flags |= GS_USB_CAN_FLAG_OVERFLOW;
		}

		LOG_HEXDUMP_DBG(buf->data, buf->len, "RX host frame");

		err = usbd_ep_enqueue(config->c_data, buf);
		if (err != 0) {
			bi = udc_get_buf_info(buf);
			LOG_ERR("failed to enqueue buffer for ep 0x%02x (err %d)", bi->ep, err);
			net_buf_unref(buf);
			continue;
		}

		k_sem_take(&data->in_sem, K_FOREVER);

		if ((can_id & GS_USB_CAN_ID_FLAG_ERR) != 0U) {
			/* Only indicate actual RX/TX activity, not error frames */
			continue;
		}

		if (data->ops.event != NULL) {
			err = data->ops.event(dev, ch, event, data->user_data);
			if (err != 0) {
				LOG_ERR("activity callback for channel %u failed (err %d)", ch,
					err);
			}
		}
	}
}

static void gs_usb_can_tx_callback(const struct device *can_dev, int error, void *user_data)
{
	struct net_buf *buf = user_data;
	uintptr_t *pchannel = net_buf_remove_mem(buf, sizeof(uintptr_t));
	struct gs_usb_channel_data *channel = UINT_TO_POINTER(*pchannel);
	struct gs_usb_data *data = CONTAINER_OF(channel, struct gs_usb_data, channels[channel->ch]);
	struct gs_usb_host_frame_hdr *hdr = (struct gs_usb_host_frame_hdr *)buf->data;
	size_t padding;
	uint8_t *tail;

	if (error != 0) {
		/* There is currently no way to report a dropped frame to the host driver */
		LOG_ERR("failed to send CAN frame (err %d)", error);
	}

#ifdef CONFIG_USBD_GS_USB_TIMESTAMP
	uint32_t timestamp = 0U;
	int err;

	if ((channel->mode & GS_USB_CAN_MODE_HW_TIMESTAMP) != 0U) {
		err = data->ops.timestamp(data->dev, &timestamp, data->user_data);
		if (err != 0) {
			LOG_ERR("failed to get TX timestamp (err %d)", err);
		}
	}
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP */

	if ((hdr->flags & GS_USB_CAN_FLAG_FD) != 0U) {
		padding = sizeof(struct gs_usb_canfd_frame);
	} else {
		padding = sizeof(struct gs_usb_can_frame);
	}

	tail = net_buf_add(buf, padding);
	memset(tail, 0, padding);

#ifdef CONFIG_USBD_GS_USB_TIMESTAMP
	if ((channel->mode & GS_USB_CAN_MODE_HW_TIMESTAMP) != 0U) {
		net_buf_add_le32(buf, timestamp);
	}
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP */

	LOG_DBG("TX done");

	k_fifo_put(&data->rx_fifo, buf);

	/* A CAN TX buffer is free again: let the TX thread send pending frames */
	k_poll_signal_raise(&data->tx_signal, 0);
}

/*
 * Send a TX host frame to the CAN controller without waiting.
 *
 * Returns 0 if the frame was handed to the CAN controller (or dropped because it is invalid or
 * the CAN controller rejected it), or -EAGAIN if the CAN controller has no free TX buffer. In
 * the latter case the host frame in buf is left unchanged, so it can be sent again later.
 */
static int gs_usb_tx_send(const struct device *dev, struct gs_usb_channel_data *channel,
			  struct net_buf *buf)
{
	const struct gs_usb_config *config = dev->config;
	struct gs_usb_host_frame_hdr hdr;
	struct can_frame frame = {0};
	uintptr_t pchannel;
	uint32_t can_id;
	uint8_t len = 0U;
	uint8_t ep;
	int err;

	/* Header was validated in gs_usb_tx_queue() */
	memcpy(&hdr, buf->data, sizeof(hdr));

	can_id = sys_le32_to_cpu(hdr.can_id);
	if ((can_id & GS_USB_CAN_ID_FLAG_IDE) != 0U) {
		frame.flags |= CAN_FRAME_IDE;
		frame.id = can_id & CAN_EXT_ID_MASK;
	} else {
		frame.id = can_id & CAN_STD_ID_MASK;
	}

	if (IS_ENABLED(CONFIG_CAN_FD_MODE)) {
		if ((hdr.flags & GS_USB_CAN_FLAG_FD) != 0U) {
			frame.flags |= CAN_FRAME_FDF;
		}

		if ((hdr.flags & GS_USB_CAN_FLAG_BRS) != 0U) {
			frame.flags |= CAN_FRAME_BRS;
		}
	}

	frame.dlc = hdr.can_dlc;

	if ((can_id & GS_USB_CAN_ID_FLAG_RTR) != 0U) {
		frame.flags |= CAN_FRAME_RTR;
	} else if (hdr.can_dlc != 0U) {
		len = can_dlc_to_bytes(frame.dlc);
		if (len > buf->len - sizeof(hdr)) {
			LOG_ERR("TX host frame DLC exceeds buffer length (%d > %d)", len,
				buf->len - sizeof(hdr));
			net_buf_unref(buf);
			return 0;
		}

		memcpy(&frame.data, buf->data + sizeof(hdr), len);
	}

	ep = gs_usb_get_bulk_in_ep_addr(config->c_data);
	gs_usb_fill_echo_frame_hdr(buf, sys_le32_to_cpu(hdr.echo_id), hdr.channel, hdr.flags, ep);

	pchannel = POINTER_TO_UINT(channel);
	net_buf_add_mem(buf, &pchannel, sizeof(pchannel));

	err = can_send(channel->dev, &frame, K_NO_WAIT, gs_usb_can_tx_callback, buf);
	if (err == -EAGAIN) {
		/* No free TX buffer: restore the host frame for a later attempt */
		net_buf_reset(buf);
		net_buf_add_mem(buf, &hdr, sizeof(hdr));
		net_buf_add_mem(buf, frame.data, len);
		return -EAGAIN;
	}

	if (err != 0) {
		/* There is no way to report a dropped frame to the host driver */
		LOG_ERR("failed to enqueue CAN frame for TX (err %d)", err);
		net_buf_unref(buf);
	}

	return 0;
}

/* Drop the pending TX host frames of a channel that was reset */
static void gs_usb_tx_flush(struct gs_usb_channel_data *channel)
{
	sys_snode_t *node;

	if (!atomic_cas(&channel->tx_flush, 1, 0)) {
		return;
	}

	while ((node = sys_slist_get(&channel->tx_pending)) != NULL) {
		net_buf_unref(CONTAINER_OF(node, struct net_buf, node));
	}

	channel->tx_pending_count = 0U;
}

/* Send pending TX host frames, in order, while the CAN controller has free TX buffers */
static void gs_usb_tx_send_pending(const struct device *dev, struct gs_usb_channel_data *channel)
{
	sys_snode_t *node;

	gs_usb_tx_flush(channel);

	while ((node = sys_slist_peek_head(&channel->tx_pending)) != NULL) {
		if (gs_usb_tx_send(dev, channel, CONTAINER_OF(node, struct net_buf, node)) ==
		    -EAGAIN) {
			break;
		}

		(void)sys_slist_get(&channel->tx_pending);
		channel->tx_pending_count--;
	}
}

/* Validate a new TX host frame, then send it or queue it on its channel */
static void gs_usb_tx_queue(const struct device *dev, struct net_buf *buf)
{
	struct gs_usb_data *data = dev->data;
	struct gs_usb_channel_data *channel;
	struct gs_usb_host_frame_hdr *hdr;

	LOG_HEXDUMP_DBG(buf->data, buf->len, "TX host frame");

	if (buf->len < sizeof(*hdr)) {
		LOG_ERR("TX host frame contains no header (%d < %d)", buf->len, sizeof(*hdr));
		net_buf_unref(buf);
		return;
	}

	hdr = (struct gs_usb_host_frame_hdr *)buf->data;

	if (hdr->channel >= data->nchannels) {
		LOG_ERR("TX host frame for non-existing channel %u", hdr->channel);
		net_buf_unref(buf);
		return;
	}

	channel = &data->channels[hdr->channel];
	gs_usb_tx_flush(channel);

	if (!channel->started) {
		LOG_ERR("channel %u not started, ignoring TX host frame", hdr->channel);
		net_buf_unref(buf);
		return;
	}

	/* Keep the frame order: never overtake frames already waiting on this channel */
	if (sys_slist_is_empty(&channel->tx_pending) &&
	    gs_usb_tx_send(dev, channel, buf) != -EAGAIN) {
		return;
	}

	/*
	 * The CAN controller has no free TX buffer (e.g. no ACK on the bus). Wait for one without
	 * blocking the TX thread, which is shared by all channels. The host limits the frames in
	 * flight per channel, so the queue only overflows if the host does not.
	 */
	if (channel->tx_pending_count >= CONFIG_USBD_GS_USB_TX_QUEUE_SIZE) {
		LOG_ERR("TX queue of channel %u full, dropping TX host frame", hdr->channel);
		net_buf_unref(buf);
		return;
	}

	sys_slist_append(&channel->tx_pending, &buf->node);
	channel->tx_pending_count++;
}

static void gs_usb_tx_thread(void *p1, void *p2, void *p3)
{
	const struct device *dev = p1;
	struct gs_usb_data *data = dev->data;
	struct k_poll_event events[] = {
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE, K_POLL_MODE_NOTIFY_ONLY,
					 &data->tx_fifo),
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_SIGNAL, K_POLL_MODE_NOTIFY_ONLY,
					 &data->tx_signal),
	};
	struct net_buf *buf;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		(void)k_poll(events, ARRAY_SIZE(events), K_FOREVER);

		events[0].state = K_POLL_STATE_NOT_READY;
		events[1].state = K_POLL_STATE_NOT_READY;
		k_poll_signal_reset(&data->tx_signal);

		/* Frames waiting for a free CAN TX buffer go first */
		for (size_t i = 0; i < data->nchannels; i++) {
			gs_usb_tx_send_pending(dev, &data->channels[i]);
		}

		while ((buf = k_fifo_get(&data->tx_fifo, K_NO_WAIT)) != NULL) {
			gs_usb_tx_queue(dev, buf);
		}
	}
}

static int gs_usb_request(struct usbd_class_data *const c_data, struct net_buf *buf, int err)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct gs_usb_data *data = dev->data;
	struct udc_buf_info *bi = udc_get_buf_info(buf);
	int ret;

	if (err != 0) {
		if (err == -ECONNABORTED) {
			LOG_WRN("request cancelled for ep 0x%02x (err %d)", bi->ep, err);
		} else {
			LOG_ERR("request failed for ep 0x%02x (err %d)", bi->ep, err);
		}

		net_buf_unref(buf);
		return 0;
	}

	LOG_DBG("request complete for ep 0x%02x (err %d)", bi->ep, err);

#ifdef CONFIG_USBD_GS_USB_COMPATIBILITY_MODE
	if (bi->ep == gs_usb_get_bulk_out1_ep_addr(c_data) ||
	    bi->ep == gs_usb_get_bulk_out2_ep_addr(c_data)) {
#else /* CONFIG_USBD_GS_USB_COMPATIBILITY_MODE */
	if (bi->ep == gs_usb_get_bulk_out2_ep_addr(c_data)) {
#endif /* CONFIG_USBD_GS_USB_COMPATIBILITY_MODE */
		if (!atomic_test_bit(&data->state, GS_USB_STATE_CLASS_ENABLED)) {
			LOG_WRN("class not enabled");
			net_buf_unref(buf);
			return 0;
		}

		k_fifo_put(&data->tx_fifo, buf);

		ret = gs_usb_out_start(c_data, bi->ep);
		if (ret != 0) {
			LOG_ERR("failed to restart OUT transfer for ep 0x%02x (err %d)", bi->ep,
				ret);
		}

		return ret;
	} else if (bi->ep == gs_usb_get_bulk_in_ep_addr(c_data)) {
		net_buf_unref(buf);
		k_sem_give(&data->in_sem);
		return 0;
	}

	LOG_WRN("request complete for unsupported ep 0x%02x", bi->ep);
	return usbd_ep_buf_free(usbd_class_get_ctx(c_data), buf);
}

static void gs_usb_enable(struct usbd_class_data *const c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct gs_usb_data *data = dev->data;
	uint8_t ep;
	int err;

	atomic_set_bit(&data->state, GS_USB_STATE_CLASS_ENABLED);
	LOG_DBG("enabled");

#ifdef CONFIG_USBD_GS_USB_COMPATIBILITY_MODE
	ep = gs_usb_get_bulk_out1_ep_addr(c_data);
	err = gs_usb_out_start(c_data, ep);
	if (err != 0) {
		LOG_ERR("failed to start OUT transfer for ep 0x%02x (err %d)", ep, err);
	}
#endif /* CONFIG_USBD_GS_USB_COMPATIBILITY_MODE */

	ep = gs_usb_get_bulk_out2_ep_addr(c_data);
	err = gs_usb_out_start(c_data, ep);
	if (err != 0) {
		LOG_ERR("failed to start OUT transfer for ep 0x%02x (err %d)", ep, err);
	}
}

static void gs_usb_disable(struct usbd_class_data *const c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct gs_usb_data *data = dev->data;
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	uint16_t ch;
	uint8_t ep;
	int err;

	atomic_clear_bit(&data->state, GS_USB_STATE_CLASS_ENABLED);

	for (ch = 0; ch < data->nchannels; ch++) {
		(void)gs_usb_reset_channel(dev, ch);
	}

	ep = gs_usb_get_bulk_in_ep_addr(c_data);
	err = usbd_ep_dequeue(uds_ctx, ep);
	if (err != 0) {
		LOG_ERR("failed to dequeue IN ep 0x%02x (err %d)", ep, err);
	}

#ifdef CONFIG_USBD_GS_USB_COMPATIBILITY_MODE
	ep = gs_usb_get_bulk_out1_ep_addr(c_data);
	err = usbd_ep_dequeue(uds_ctx, ep);
	if (err != 0) {
		LOG_ERR("failed to dequeue OUT ep 0x%02x (err %d)", ep, err);
	}
#endif /* CONFIG_USBD_GS_USB_COMPATIBILITY_MODE */

	ep = gs_usb_get_bulk_out2_ep_addr(c_data);
	err = usbd_ep_dequeue(uds_ctx, ep);
	if (err != 0) {
		LOG_ERR("failed to dequeue OUT ep 0x%02x (err %d)", ep, err);
	}

	atomic_clear(&data->out_pending);
	(void)k_work_cancel(&data->out_work);

	k_sem_reset(&data->in_sem);

	LOG_DBG("disabled");
}

static uint32_t gs_usb_features_from_ops(struct gs_usb_ops *ops)
{
	uint32_t features = 0U;

	if (UTIL_AND(IS_ENABLED(CONFIG_USBD_GS_USB_TIMESTAMP), ops->timestamp != NULL)) {
		features |= GS_USB_CAN_FEATURE_HW_TIMESTAMP;
	}

	if (UTIL_AND(IS_ENABLED(CONFIG_USBD_GS_USB_IDENTIFICATION), ops->event != NULL)) {
		features |= GS_USB_CAN_FEATURE_IDENTIFY;
	}

	if (UTIL_AND(IS_ENABLED(CONFIG_USBD_GS_USB_TERMINATION),
		     ops->set_termination != NULL && ops->get_termination != NULL)) {
		features |= GS_USB_CAN_FEATURE_TERMINATION;
	}

	return features;
}

static uint32_t gs_usb_features_from_capabilities(can_mode_t caps)
{
	uint32_t features = 0U;

	if ((caps & CAN_MODE_LOOPBACK) != 0U) {
		features |= GS_USB_CAN_FEATURE_LOOP_BACK;
	}

	if ((caps & CAN_MODE_LISTENONLY) != 0U) {
		features |= GS_USB_CAN_FEATURE_LISTEN_ONLY;
	}

	if ((caps & CAN_MODE_FD) != 0U) {
		features |= GS_USB_CAN_FEATURE_FD;
		features |= GS_USB_CAN_FEATURE_BT_CONST_EXT;
	}

	if ((caps & CAN_MODE_ONE_SHOT) != 0U) {
		features |= GS_USB_CAN_FEATURE_ONE_SHOT;
	}

	if ((caps & CAN_MODE_3_SAMPLES) != 0U) {
		features |= GS_USB_CAN_FEATURE_TRIPLE_SAMPLE;
	}

	return features;
}

static int gs_usb_reset_channel(const struct device *dev, uint16_t ch)
{
	struct gs_usb_data *data = dev->data;
	struct gs_usb_channel_data *channel;
	int err;

	if (ch >= data->nchannels) {
		LOG_ERR("attempt to reset non-existing channel %u", ch);
		return -EINVAL;
	}

	channel = &data->channels[ch];
	channel->mode = GS_USB_CAN_MODE_NORMAL;
	channel->started = false;
	channel->busoff = false;
	k_sem_reset(&channel->rx_overflows);

	/* The TX thread drops the frames still waiting on this channel */
	atomic_set(&channel->tx_flush, 1);
	k_poll_signal_raise(&data->tx_signal, 0);

	err = can_stop(channel->dev);
	if (err != 0 && err != -EALREADY) {
		LOG_ERR("failed to stop channel %u (err %d)", ch, err);
		return err;
	}

	return 0;
}

static int gs_usb_register_channel(struct gs_usb_channel_data *channel, uint16_t ch,
				   const struct device *can_dev, uint32_t common_features)
{
	const struct can_filter filters[] = {
		{
			.id = 0U,
			.mask = 0U,
			.flags = 0U,
		},
		{
			.id = 0U,
			.mask = 0U,
			.flags = CAN_FILTER_IDE,
		},
	};
	can_mode_t caps;
	int err;
	int i;

	k_sem_init(&channel->rx_overflows, 0U, K_SEM_MAX_LIMIT);
	sys_slist_init(&channel->tx_pending);

	if (!device_is_ready(can_dev)) {
		LOG_ERR("channel %d CAN device not ready", ch);
		return -ENODEV;
	}

	err = can_get_capabilities(can_dev, &caps);
	if (err != 0) {
		LOG_ERR("failed to get capabilities for channel %u (err %d)", ch, err);
		return err;
	}

	for (i = 0; i < ARRAY_SIZE(filters); i++) {
		err = can_add_rx_filter(can_dev, gs_usb_can_rx_callback, channel, &filters[i]);
		if (err < 0) {
			LOG_ERR("failed to add filter %d to channel %d (err %d)", i, ch, err);
			return err;
		}
	}

	can_init_state_change_callback(&channel->state_change_callback,
				       gs_usb_can_state_change_callback_handler);

	err = can_add_state_change_callback(can_dev, &channel->state_change_callback);
	if (err != 0) {
		LOG_ERR("failed to add state change callback for channel %d (err %d)", ch, err);
		return err;
	}

	channel->ch = ch;
	channel->dev = can_dev;
	channel->features = common_features;
	channel->features |= gs_usb_features_from_capabilities(caps);

	LOG_DBG("channel %d features = 0x%08x", ch, channel->features);

	return 0;
}

int gs_usb_register(const struct device *dev, const struct device **channels, size_t nchannels,
		    const struct gs_usb_ops *ops, void *user_data)
{
	struct gs_usb_data *data = dev->data;
	uint32_t common_features = GS_USB_CAN_FEATURE_GET_STATE;
	int err;
	int ch;

	if (nchannels < 1U || nchannels > ARRAY_SIZE(data->channels)) {
		LOG_ERR("unsupported number of CAN channels %u", nchannels);
		return -ENOTSUP;
	}

	if (ops != NULL) {
		data->ops = *ops;
	}

	data->nchannels = nchannels;
	data->user_data = user_data;

	common_features |= gs_usb_features_from_ops(&data->ops);

	for (ch = 0; ch < nchannels; ch++) {
		err = gs_usb_register_channel(&data->channels[ch], ch, channels[ch],
					      common_features);
		if (err != 0U) {
			LOG_ERR("failed to register channel %d (err %d)", ch, err);
			return err;
		}
	}

	return 0;
}

static const void *gs_usb_get_desc(struct usbd_class_data *const c_data,
				   const enum usbd_speed speed)
{
	const struct device *dev = usbd_class_get_private(c_data);
	const struct gs_usb_config *config = dev->config;

#if USBD_SUPPORTS_HIGH_SPEED
	if (speed == USBD_SPEED_HS) {
		return config->hs_desc;
	}
#endif /* USBD_SUPPORTS_HIGH_SPEED */

	return config->fs_desc;
}

static int gs_usb_preinit(const struct device *dev)
{
	struct gs_usb_data *data = dev->data;

	data->dev = dev;

	k_sem_init(&data->in_sem, 0, 1);
	k_work_init(&data->out_work, gs_usb_out_work_handler);
	k_fifo_init(&data->rx_fifo);
	k_fifo_init(&data->tx_fifo);
	k_poll_signal_init(&data->tx_signal);

	k_thread_create(&data->rx_thread, data->rx_stack, K_KERNEL_STACK_SIZEOF(data->rx_stack),
			gs_usb_rx_thread, (void *)dev, NULL, NULL,
			CONFIG_USBD_GS_USB_RX_THREAD_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&data->rx_thread, "gs_usb_rx");

	k_thread_create(&data->tx_thread, data->tx_stack, K_KERNEL_STACK_SIZEOF(data->tx_stack),
			gs_usb_tx_thread, (void *)dev, NULL, NULL,
			CONFIG_USBD_GS_USB_TX_THREAD_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&data->tx_thread, "gs_usb_tx");

	return 0;
}

static int gs_usb_init(struct usbd_class_data *c_data)
{
	const struct device *dev = usbd_class_get_private(c_data);
	struct usbd_context *uds_ctx = usbd_class_get_ctx(c_data);
	const struct gs_usb_config *config = dev->config;
	struct gs_usb_desc *desc = config->desc;
	int err;

	LOG_DBG("initialized class instance %p, interface number %u", c_data,
		desc->if0.bInterfaceNumber);

	if (config->if0_str_desc != NULL) {
		err = usbd_add_descriptor(uds_ctx, config->if0_str_desc);
		if (err != 0 && err != -EALREADY) {
			LOG_ERR("failed to add interface string descriptor (err %d)", err);
		} else {
			desc->if0.iInterface = usbd_str_desc_get_idx(config->if0_str_desc);
		}
	}

	return 0;
}

/* clang-format off */
static const struct usbd_cctx_vendor_req gs_usb_vendor_requests =
	USBD_VENDOR_REQ(GS_USB_REQUEST_HOST_FORMAT,
			GS_USB_REQUEST_BITTIMING,
			GS_USB_REQUEST_MODE,
			GS_USB_REQUEST_BT_CONST,
			GS_USB_REQUEST_DEVICE_CONFIG,
#ifdef CONFIG_USBD_GS_USB_TIMESTAMP
			GS_USB_REQUEST_TIMESTAMP,
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP */
			GS_USB_REQUEST_IDENTIFY,
			GS_USB_REQUEST_DATA_BITTIMING,
			GS_USB_REQUEST_BT_CONST_EXT,
#ifdef CONFIG_USBD_GS_USB_TERMINATION
			GS_USB_REQUEST_SET_TERMINATION,
			GS_USB_REQUEST_GET_TERMINATION,
#endif /* CONFIG_USBD_GS_USB_TERMINATION */
			GS_USB_REQUEST_GET_STATE);
/* clang-format on */

static const struct usbd_class_api gs_usb_api = {
	.control_to_dev = gs_usb_control_to_dev,
	.control_to_host = gs_usb_control_to_host,
	.request = gs_usb_request,
#ifdef CONFIG_USBD_GS_USB_TIMESTAMP_SOF
	.sof = gs_usb_sof,
#endif /* CONFIG_USBD_GS_USB_TIMESTAMP_SOF */
	.enable = gs_usb_enable,
	.disable = gs_usb_disable,
	.get_desc = gs_usb_get_desc,
	.init = gs_usb_init,
};

#define GS_USB_DEFINE_DESCRIPTOR(n)                                                                \
	static struct gs_usb_desc gs_usb_desc_##n = {                                              \
		.if0 = {                                                                           \
				.bLength = sizeof(struct usb_if_descriptor),                       \
				.bDescriptorType = USB_DESC_INTERFACE,                             \
				.bInterfaceNumber = 0,                                             \
				.bAlternateSetting = 0,                                            \
				.bNumEndpoints =                                                   \
				COND_CODE_1(CONFIG_USBD_GS_USB_COMPATIBILITY_MODE, (3), (2)),      \
				.bInterfaceClass = USB_BCC_VENDOR,                                 \
				.bInterfaceSubClass = 0,                                           \
				.bInterfaceProtocol = 0,                                           \
				.iInterface = 0,                                                   \
		},                                                                                 \
		.if0_in_ep = {                                                                     \
				.bLength = sizeof(struct usb_ep_descriptor),                       \
				.bDescriptorType = USB_DESC_ENDPOINT,                              \
				.bEndpointAddress = GS_USB_IN_EP_ADDR,                             \
				.bmAttributes = USB_EP_TYPE_BULK,                                  \
				.wMaxPacketSize = sys_cpu_to_le16(64),                             \
				.bInterval = 0x00,                                                 \
		},                                                                                 \
		IF_ENABLED(CONFIG_USBD_GS_USB_COMPATIBILITY_MODE, (                                \
		.if0_out1_ep = {                                                                   \
				.bLength = sizeof(struct usb_ep_descriptor),                       \
				.bDescriptorType = USB_DESC_ENDPOINT,                              \
				.bEndpointAddress = GS_USB_OUT1_EP_ADDR,                           \
				.bmAttributes = USB_EP_TYPE_BULK,                                  \
				.wMaxPacketSize = sys_cpu_to_le16(64U),                            \
				.bInterval = 0x00,                                                 \
		},))                                                                               \
		.if0_out2_ep = {                                                                   \
				.bLength = sizeof(struct usb_ep_descriptor),                       \
				.bDescriptorType = USB_DESC_ENDPOINT,                              \
				.bEndpointAddress = GS_USB_OUT2_EP_ADDR,                           \
				.bmAttributes = USB_EP_TYPE_BULK,                                  \
				.wMaxPacketSize = sys_cpu_to_le16(64U),                            \
				.bInterval = 0x00,                                                 \
		},                                                                                 \
		IF_ENABLED(USBD_SUPPORTS_HIGH_SPEED, (                                             \
		.if0_hs_in_ep = {                                                                  \
				.bLength = sizeof(struct usb_ep_descriptor),                       \
				.bDescriptorType = USB_DESC_ENDPOINT,                              \
				.bEndpointAddress = GS_USB_IN_EP_ADDR,                             \
				.bmAttributes = USB_EP_TYPE_BULK,                                  \
				.wMaxPacketSize = sys_cpu_to_le16(512),                            \
				.bInterval = 0x00,                                                 \
		},                                                                                 \
		IF_ENABLED(CONFIG_USBD_GS_USB_COMPATIBILITY_MODE, (                                \
		.if0_hs_out1_ep = {                                                                \
				.bLength = sizeof(struct usb_ep_descriptor),                       \
				.bDescriptorType = USB_DESC_ENDPOINT,                              \
				.bEndpointAddress = GS_USB_OUT1_EP_ADDR,                           \
				.bmAttributes = USB_EP_TYPE_BULK,                                  \
				.wMaxPacketSize = sys_cpu_to_le16(512U),                           \
				.bInterval = 0x00,                                                 \
		},))                                                                               \
		.if0_hs_out2_ep = {                                                                \
				.bLength = sizeof(struct usb_ep_descriptor),                       \
				.bDescriptorType = USB_DESC_ENDPOINT,                              \
				.bEndpointAddress = GS_USB_OUT2_EP_ADDR,                           \
				.bmAttributes = USB_EP_TYPE_BULK,                                  \
				.wMaxPacketSize = sys_cpu_to_le16(512U),                           \
				.bInterval = 0x00,                                                 \
		},))                                                                               \
		.nil_desc = {                                                                      \
				.bLength = 0,                                                      \
				.bDescriptorType = 0,                                              \
		},                                                                                 \
	};                                                                                         \
                                                                                                   \
	static const struct usb_desc_header *const gs_usb_fs_desc_##n[] = {                        \
		(struct usb_desc_header *)&gs_usb_desc_##n.if0,                                    \
		(struct usb_desc_header *)&gs_usb_desc_##n.if0_in_ep,                              \
		IF_ENABLED(CONFIG_USBD_GS_USB_COMPATIBILITY_MODE, (                                \
		(struct usb_desc_header *)&gs_usb_desc_##n.if0_out1_ep,))                          \
		(struct usb_desc_header *)&gs_usb_desc_##n.if0_out2_ep,                            \
		(struct usb_desc_header *)&gs_usb_desc_##n.nil_desc,                               \
	};                                                                                         \
                                                                                                   \
	IF_ENABLED(USBD_SUPPORTS_HIGH_SPEED, (                                                     \
	static const struct usb_desc_header *const gs_usb_hs_desc_##n[] = {                        \
		(struct usb_desc_header *)&gs_usb_desc_##n.if0,                                    \
		(struct usb_desc_header *)&gs_usb_desc_##n.if0_hs_in_ep,                           \
		IF_ENABLED(CONFIG_USBD_GS_USB_COMPATIBILITY_MODE, (                                \
		(struct usb_desc_header *)&gs_usb_desc_##n.if0_hs_out1_ep,))                       \
		(struct usb_desc_header *)&gs_usb_desc_##n.if0_hs_out2_ep,                         \
		(struct usb_desc_header *)&gs_usb_desc_##n.nil_desc,                               \
	}))

#define USBD_GS_USB_DT_DEVICE_DEFINE(n)                                                            \
	GS_USB_DEFINE_DESCRIPTOR(n);                                                               \
                                                                                                   \
	USBD_DEFINE_CLASS(gs_usb_##n, &gs_usb_api, (void *)DEVICE_DT_GET(DT_DRV_INST(n)),          \
			  &gs_usb_vendor_requests);                                                \
                                                                                                   \
	static struct gs_usb_data gs_usb_data_##n;                                                 \
                                                                                                   \
	static void gs_usb_buf_destroy_##n(struct net_buf *buf)                                    \
	{                                                                                          \
		gs_usb_buf_destroy(&gs_usb_data_##n, buf);                                         \
	}                                                                                          \
                                                                                                   \
	UDC_BUF_POOL_DEFINE(gs_usb_pool_##n, CONFIG_USBD_GS_USB_POOL_SIZE,                         \
			    GS_USB_HOST_FRAME_MAX_SIZE, sizeof(struct udc_buf_info),               \
			    gs_usb_buf_destroy_##n);                                               \
                                                                                                   \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(n, label), (                                              \
			USBD_DESC_STRING_DEFINE(gs_usb_if0_str_desc_##n,                           \
						DT_INST_PROP(n, label),                            \
						USBD_DUT_STRING_INTERFACE);))                      \
                                                                                                   \
	static const struct gs_usb_config gs_usb_config_##n = {                                    \
		.desc = &gs_usb_desc_##n,                                                          \
		.c_data = &gs_usb_##n,                                                             \
		.fs_desc = gs_usb_fs_desc_##n,                                                     \
		IF_ENABLED(USBD_SUPPORTS_HIGH_SPEED, (                                             \
		.hs_desc = gs_usb_hs_desc_##n,))                                                   \
		.pool = &gs_usb_pool_##n,                                                          \
		IF_ENABLED(DT_INST_NODE_HAS_PROP(n, label), (                                      \
			.if0_str_desc = &gs_usb_if0_str_desc_##n,))                                \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, gs_usb_preinit, NULL, &gs_usb_data_##n, &gs_usb_config_##n,       \
			      POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEVICE, &gs_usb_api);

DT_INST_FOREACH_STATUS_OKAY(USBD_GS_USB_DT_DEVICE_DEFINE);
