#include <stdlib.h>
#include <stdint.h>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <string.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>

#include <linux/dvb/dmx.h>
#include <linux/dvb/frontend.h>
#ifdef HAVE_JANSSON
#include <jansson.h>
#endif

#include "fastvideo.h"
#include "sconfig.h"
#include "log.h"

#define TS_PACKETSIZE 188
#define TS_FRAMESIZE (7 * TS_PACKETSIZE)
#define MAX_BUFFER 64
#define MAX_PROPERTIES (DTV_IOCTL_MAX_MSGS - 2)
#define TUNE_RETRIES 50

#define MODE_READPACKET 0x01

static const char sdvb_defaultdevice[] = "/dev/dvb/adapter0/demux0";

typedef enum
{
	DVB_T,
	DVB_S,
	DVB_N,
} DVB_TYPE_e;
typedef struct DVBConfig_s DVBConfig_t;
struct DVBConfig_s
{
	DeviceConf_t parent;
	const char *device;
	const char *frontend;
	DVB_TYPE_e type;
	uint16_t pid;
};

typedef struct DVB_s DVB_t;
struct DVB_s
{
	DVBConfig_t *config;
	int fd;
	int fe;
	char *frontend;
	struct dtv_property props[MAX_PROPERTIES];
	int nprops;
	uint16_t pid;
	uint32_t framesize;
	FrameBuffer_t buffers[MAX_BUFFER];
	int nbuffers;
	int mode;
};

#define READMODE_DMXBUFFERSIZE (1024 * 1024)

static int sdvb_loadjsonsettings(DVB_t *dev, void *jconfig);
static int sdvb_loadjsonconfiguration(void *arg, void *entry);

typedef struct _DVBValue_s _DVBValue_t;
struct _DVBValue_s
{
	const char *name;
	uint32_t value;
};

static const _DVBValue_t _dvb_deliverysystems[] =
{
	{"DVB-T", SYS_DVBT}, {"DVB-T2", SYS_DVBT2},
	{"DVB-S", SYS_DVBS}, {"DVB-S2", SYS_DVBS2},
	{"DVB-C", SYS_DVBC_ANNEX_A}, {"DVB-C/B", SYS_DVBC_ANNEX_B}, {"DVB-C/C", SYS_DVBC_ANNEX_C},
	{"ATSC", SYS_ATSC}, {"ISDB-T", SYS_ISDBT}, {"DTMB", SYS_DTMB},
	{NULL, 0},
};
static const _DVBValue_t _dvb_modulations[] =
{
	{"QPSK", QPSK}, {"QAM16", QAM_16}, {"QAM32", QAM_32}, {"QAM64", QAM_64},
	{"QAM128", QAM_128}, {"QAM256", QAM_256}, {"QAM-AUTO", QAM_AUTO}, {"AUTO", QAM_AUTO},
	{"8VSB", VSB_8}, {"16VSB", VSB_16}, {"8PSK", PSK_8}, {"16APSK", APSK_16}, {"32APSK", APSK_32},
	{"DQPSK", DQPSK}, {"QAM4-NR", QAM_4_NR},
	{NULL, 0},
};
static const _DVBValue_t _dvb_inversions[] =
{
	{"off", INVERSION_OFF}, {"on", INVERSION_ON}, {"auto", INVERSION_AUTO},
	{NULL, 0},
};
static const _DVBValue_t _dvb_coderates[] =
{
	{"none", FEC_NONE}, {"1/2", FEC_1_2}, {"2/3", FEC_2_3}, {"3/4", FEC_3_4},
	{"4/5", FEC_4_5}, {"5/6", FEC_5_6}, {"6/7", FEC_6_7}, {"7/8", FEC_7_8},
	{"8/9", FEC_8_9}, {"auto", FEC_AUTO}, {"3/5", FEC_3_5}, {"9/10", FEC_9_10},
	{"2/5", FEC_2_5},
	{NULL, 0},
};
static const _DVBValue_t _dvb_guardintervals[] =
{
	{"1/32", GUARD_INTERVAL_1_32}, {"1/16", GUARD_INTERVAL_1_16}, {"1/8", GUARD_INTERVAL_1_8},
	{"1/4", GUARD_INTERVAL_1_4}, {"auto", GUARD_INTERVAL_AUTO}, {"1/128", GUARD_INTERVAL_1_128},
	{"19/128", GUARD_INTERVAL_19_128}, {"19/256", GUARD_INTERVAL_19_256},
	{NULL, 0},
};
static const _DVBValue_t _dvb_transmissionmodes[] =
{
	{"2k", TRANSMISSION_MODE_2K}, {"8k", TRANSMISSION_MODE_8K}, {"auto", TRANSMISSION_MODE_AUTO},
	{"4k", TRANSMISSION_MODE_4K}, {"1k", TRANSMISSION_MODE_1K}, {"16k", TRANSMISSION_MODE_16K},
	{"32k", TRANSMISSION_MODE_32K},
	{NULL, 0},
};
static const _DVBValue_t _dvb_hierarchies[] =
{
	{"none", HIERARCHY_NONE}, {"1", HIERARCHY_1}, {"2", HIERARCHY_2}, {"4", HIERARCHY_4},
	{"auto", HIERARCHY_AUTO},
	{NULL, 0},
};
static const _DVBValue_t _dvb_voltages[] =
{
	{"13", SEC_VOLTAGE_13}, {"18", SEC_VOLTAGE_18}, {"off", SEC_VOLTAGE_OFF},
	{NULL, 0},
};
/// the first entry is used for json true, the second for json false
static const _DVBValue_t _dvb_tones[] =
{
	{"on", SEC_TONE_ON}, {"off", SEC_TONE_OFF},
	{NULL, 0},
};
static const _DVBValue_t _dvb_pilots[] =
{
	{"on", PILOT_ON}, {"off", PILOT_OFF}, {"auto", PILOT_AUTO},
	{NULL, 0},
};
static const _DVBValue_t _dvb_rolloffs[] =
{
	{"35", ROLLOFF_35}, {"20", ROLLOFF_20}, {"25", ROLLOFF_25}, {"auto", ROLLOFF_AUTO},
	{NULL, 0},
};

typedef struct _DVBProperty_s _DVBProperty_t;
struct _DVBProperty_s
{
	const char *name;
	uint32_t cmd;
	const _DVBValue_t *values; ///< names allowed for the value, integers are always allowed
};

static const _DVBProperty_t _dvb_properties[] =
{
	{"delivery-system", DTV_DELIVERY_SYSTEM, _dvb_deliverysystems},
	{"frequency", DTV_FREQUENCY, NULL},
	{"bandwidth", DTV_BANDWIDTH_HZ, NULL},
	{"symbol-rate", DTV_SYMBOL_RATE, NULL},
	{"modulation", DTV_MODULATION, _dvb_modulations},
	{"inversion", DTV_INVERSION, _dvb_inversions},
	{"inner-fec", DTV_INNER_FEC, _dvb_coderates},
	{"code-rate-hp", DTV_CODE_RATE_HP, _dvb_coderates},
	{"code-rate-lp", DTV_CODE_RATE_LP, _dvb_coderates},
	{"guard-interval", DTV_GUARD_INTERVAL, _dvb_guardintervals},
	{"transmission-mode", DTV_TRANSMISSION_MODE, _dvb_transmissionmodes},
	{"hierarchy", DTV_HIERARCHY, _dvb_hierarchies},
	{"voltage", DTV_VOLTAGE, _dvb_voltages},
	{"tone", DTV_TONE, _dvb_tones},
	{"pilot", DTV_PILOT, _dvb_pilots},
	{"rolloff", DTV_ROLLOFF, _dvb_rolloffs},
	{"stream-id", DTV_STREAM_ID, NULL},
	{NULL, 0, NULL},
};

static const _DVBProperty_t *_dvb_findproperty(const char *name, uint32_t cmd)
{
	for (const _DVBProperty_t *property = _dvb_properties; property->name; property++)
	{
		if ((name && !strcasecmp(property->name, name)) || (!name && property->cmd == cmd))
			return property;
	}
	return NULL;
}

static int _dvb_setproperty(DVB_t *dev, uint32_t cmd, uint32_t value)
{
	int i = 0;
	for (; i < dev->nprops && dev->props[i].cmd != cmd; i++);
	if (i == MAX_PROPERTIES)
	{
		err("sdvb: too many properties");
		return -1;
	}
	if (i == dev->nprops)
		dev->nprops++;
	dev->props[i].cmd = cmd;
	dev->props[i].u.data = value;
	return 0;
}

static int _dvb_getproperty(DVB_t *dev, uint32_t cmd, uint32_t *value)
{
	for (int i = 0; i < dev->nprops; i++)
	{
		if (dev->props[i].cmd == cmd)
		{
			*value = dev->props[i].u.data;
			return 0;
		}
	}
	return -1;
}

static void _dvb_defaultproperties(DVB_t *dev, DVB_TYPE_e type)
{
	switch (type)
	{
	case DVB_T:
		_dvb_setproperty(dev, DTV_DELIVERY_SYSTEM, SYS_DVBT);
		_dvb_setproperty(dev, DTV_BANDWIDTH_HZ, 8000000);
		_dvb_setproperty(dev, DTV_MODULATION, QAM_AUTO);
		_dvb_setproperty(dev, DTV_INVERSION, INVERSION_AUTO);
		_dvb_setproperty(dev, DTV_CODE_RATE_HP, FEC_AUTO);
		_dvb_setproperty(dev, DTV_CODE_RATE_LP, FEC_AUTO);
		_dvb_setproperty(dev, DTV_GUARD_INTERVAL, GUARD_INTERVAL_AUTO);
		_dvb_setproperty(dev, DTV_TRANSMISSION_MODE, TRANSMISSION_MODE_AUTO);
		_dvb_setproperty(dev, DTV_HIERARCHY, HIERARCHY_AUTO);
	break;
	case DVB_S:
		_dvb_setproperty(dev, DTV_DELIVERY_SYSTEM, SYS_DVBS);
		_dvb_setproperty(dev, DTV_MODULATION, QPSK);
		_dvb_setproperty(dev, DTV_INVERSION, INVERSION_AUTO);
		_dvb_setproperty(dev, DTV_INNER_FEC, FEC_AUTO);
	break;
	default:
	break;
	}
}

static char *_dvb_frontendpath(const char *demux)
{
	const char *suffix = strstr(demux, "demux");
	if (suffix == NULL)
		return strdup("/dev/dvb/adapter0/frontend0");
	size_t len = suffix - demux;
	suffix += sizeof("demux") - 1;
	char *path = malloc(len + sizeof("frontend") + strlen(suffix));
	memcpy(path, demux, len);
	strcpy(path + len, "frontend");
	strcat(path, suffix);
	return path;
}

static int _dvb_tune(DVB_t *dev)
{
	uint32_t frequency = 0;
	if (_dvb_getproperty(dev, DTV_FREQUENCY, &frequency) < 0)
	{
		dbg("sdvb: no frequency, the frontend is not tuned");
		return 0;
	}
	if (dev->fe < 0)
		dev->fe = open(dev->frontend, O_RDWR | O_CLOEXEC);
	if (dev->fe < 0)
	{
		err("sdvb: open %s error %m", dev->frontend);
		return -1;
	}

	struct dtv_property props[MAX_PROPERTIES + 2] = {0};
	int nprops = 0;
	props[nprops++].cmd = DTV_CLEAR;

	uint32_t delivery;
	if (_dvb_getproperty(dev, DTV_DELIVERY_SYSTEM, &delivery) == 0)
	{
		props[nprops].cmd = DTV_DELIVERY_SYSTEM;
		props[nprops++].u.data = delivery;
	}
	for (int i = 0; i < dev->nprops; i++)
	{
		if (dev->props[i].cmd != DTV_DELIVERY_SYSTEM)
			props[nprops++] = dev->props[i];
	}
	props[nprops++].cmd = DTV_TUNE;
	struct dtv_properties dtv = { .num = nprops, .props = props };
	if (ioctl(dev->fe, FE_SET_PROPERTY, &dtv) < 0)
	{
		err("sdvb: frontend properties error %m");
		return -1;
	}

	for (int i = 0; i < TUNE_RETRIES; i++)
	{
		fe_status_t status = 0;
		if (ioctl(dev->fe, FE_READ_STATUS, &status) == 0 && (status & FE_HAS_LOCK))
		{
			warn("sdvb: signal locked on %u", frequency);
			return 0;
		}
		usleep(100000);
	}
	err("sdvb: no signal on %u", frequency);
	return -1;
}

static int _dvb_changepid(DVB_t *dev, uint16_t pid)
{
	struct dmx_pes_filter_params filter = {0};
	filter.pid = pid;
	if (pid == 0)
	{
		uint16_t pids[5] = {0};
		if (ioctl(dev->fd, DMX_GET_PES_PIDS, pids) != 0)
			return -1;
		filter.pid = pids[DMX_PES_VIDEO0];
	}
	warn("sdvb: filter pid %#x", filter.pid);
	filter.input = DMX_IN_FRONTEND;
	filter.output = DMX_OUT_TSDEMUX_TAP;
	filter.pes_type = DMX_PES_OTHER;
	filter.flags = DMX_IMMEDIATE_START;
	if (ioctl(dev->fd, DMX_SET_PES_FILTER, &filter) != 0)
	{
		err("sdvb: filter pid %#x error %m", filter.pid);
		return -1;
	}
	return 0;
}

static DVB_t *sdvb_create2(int fd, const char *devicename, device_type_e type, DVBConfig_t *config)
{
	DVB_t *dev = calloc(1, sizeof(*dev));
	dev->fd = fd;
	dev->fe = -1;
	if (config && config->frontend)
		dev->frontend = strdup(config->frontend);
	else
		dev->frontend = _dvb_frontendpath(devicename);
	dev->framesize = TS_FRAMESIZE;
	if (config)
		_dvb_defaultproperties(dev, config->type);
	if (config)
		dev->pid = config->pid;
	_dvb_changepid(dev, dev->pid);
	return dev;
}

static DVB_t *sdvb_create(const char *devicename, device_type_e type, DVBConfig_t *config)
{
	DVB_t *dev = NULL;
	const char *device = devicename;
	if (config && config->device)
		device = config->device;
	int fd = open(device, O_RDWR | O_NONBLOCK | O_CLOEXEC, 0);
	if (fd < 0)
	{
		err("sdvb: open %s error %m", device);
		return NULL;
	}
	dev = sdvb_create2(fd, device, type, config);
	return dev;
}

static int sdvb_requestbuffer(DVB_t *dev, enum buf_type_e t, ...)
{
	va_list ap;
	va_start(ap, t);

	struct dmx_requestbuffers reqbuffers = {0};
	if ((t & buf_type_master) && !(dev->mode & MODE_READPACKET))
	{
		reqbuffers.count = MAX_BUFFER;
		reqbuffers.size = dev->framesize;
		if (ioctl(dev->fd, DMX_REQBUFS, &reqbuffers) == 0)
		{
			dev->nbuffers = reqbuffers.count;
			if (dev->nbuffers > MAX_BUFFER)
				dev->nbuffers = MAX_BUFFER;
			warn("sdvb: %d buffers of %u bytes", dev->nbuffers, reqbuffers.size);
		}
		else if (errno == ENOTTY)
		{
			warn("sdvb: demux without mmap support, read mode");
			dev->mode |= MODE_READPACKET;
			ioctl(dev->fd, DMX_STOP, 0);
			if (ioctl(dev->fd, DMX_SET_BUFFER_SIZE, READMODE_DMXBUFFERSIZE) != 0)
				warn("sdvb: demux buffer size error %m");
		}
		else
		{
			err("sdvb: request buffers error %m");
			va_end(ap);
			return -1;
		}
	}

	if (dev->mode & MODE_READPACKET)
	{
		int ret = -1;
		/// only memory buffers allocated here can be filled by read()
		if (t == (buf_type_memory | buf_type_master))
		{
			if (dev->nbuffers == 0)
			{
				for (int i = 0; i < MAX_BUFFER; i++, dev->nbuffers++)
				{
					dev->buffers[i].mem = malloc(dev->framesize);
					if (dev->buffers[i].mem == NULL)
						break;
					dev->buffers[i].id = i;
					dev->buffers[i].size = dev->framesize;
				}
				warn("sdvb: %d buffers of %u bytes for read", dev->nbuffers, dev->framesize);
			}
			int *ntargets = va_arg(ap, int *);
			void ***targets = va_arg(ap, void ***);
			size_t *psize = va_arg(ap, size_t *);
			if (targets != NULL)
			{
				*targets = calloc(dev->nbuffers, sizeof(void*));
				for (int i = 0; i < dev->nbuffers; i++)
					(*targets)[i] = dev->buffers[i].mem;
			}
			if (ntargets != NULL)
				*ntargets = dev->nbuffers;
			if (psize != NULL)
				*psize = dev->framesize;
			ret = (dev->nbuffers > 0)? 0 : -1;
		}
		va_end(ap);
		return ret;
	}

	switch (t)
	{
		case (buf_type_memory | buf_type_master):
		{
			for (int i = 0; i < dev->nbuffers; i++)
			{
				struct dmx_buffer buffer = {0};
				buffer.index = i;
				if (ioctl(dev->fd, DMX_QUERYBUF, &buffer) != 0)
				{
					va_end(ap);
					return -1;
				}
				dev->buffers[i].size = buffer.length;
				dev->buffers[i].mem = mmap(NULL, buffer.length, PROT_READ | PROT_WRITE, MAP_SHARED, dev->fd, buffer.offset);
			}
			int *ntargets = va_arg(ap, int *);
			void ***targets = va_arg(ap, void ***);
			size_t *psize = va_arg(ap, size_t *);
			if (targets != NULL)
			{
				*targets = calloc(dev->nbuffers, sizeof(void*));
				for (int i = 0; i < dev->nbuffers; i++)
				{
					(*targets)[i] = dev->buffers[i].mem;
				}
			}
			if (ntargets != NULL)
				*ntargets = dev->nbuffers;
			if (psize != NULL)
				*psize = dev->buffers[0].size;
		}
		break;
		case buf_type_dmabuf:
		{
			int ntargets = va_arg(ap, int);
			int *targets = va_arg(ap, int *);
			size_t size = va_arg(ap, size_t);
			for (int i = 0; i < ntargets; i++)
			{
				dev->buffers[i].size = size;
				dev->buffers[i].dma_buf = targets[i];
			}
			dev->nbuffers = ntargets;
			va_end(ap);
			return -1;
		}
		break;
		case buf_type_dmabuf | buf_type_master:
		{
			for (int i = 0; i < dev->nbuffers; i++)
			{
				struct dmx_exportbuffer buffer = {0};
				buffer.index = i;
				if (ioctl(dev->fd, DMX_EXPBUF, &buffer) != 0)
				{
					va_end(ap);
					return -1;
				}
				dev->buffers[i].size = reqbuffers.size;
				dev->buffers[i].dma_buf = buffer.fd;
			}
			int *ntargets = va_arg(ap, int *);
			int **targets = va_arg(ap, int **);
			size_t *psize = va_arg(ap, size_t *);
			if (targets != NULL)
			{
				*targets = calloc(dev->nbuffers, sizeof(int));
				for (int i = 0; i < dev->nbuffers; i++)
				{
					(*targets)[i] = dev->buffers[i].dma_buf;
				}
			}
			if (ntargets != NULL)
				*ntargets = dev->nbuffers;
			if (psize != NULL)
				*psize = dev->buffers[0].size;
		}
		break;
		default:
			va_end(ap);
			return -1;
	}
	va_end(ap);
	return 0;
}

static int sdvb_fd(DVB_t *dev, int writer)
{
	return dev->fd;
}

static int sdvb_start(DVB_t *dev)
{
	for (int i = 0; i < dev->nbuffers && (dev->mode & MODE_READPACKET); i++)
		dev->buffers[i].state = queued;
	for (int i = 0; i < dev->nbuffers && !(dev->mode & MODE_READPACKET); i++)
	{
		struct dmx_buffer buffer = {0};
		buffer.index = i;
		if (ioctl(dev->fd, DMX_QBUF, &buffer) != 0)
		{
			err("sdvb: buffer %d queuing error %m", i);
			return -1;
		}
	}
	if (ioctl(dev->fd, DMX_START, 0) != 0)
		return -1;
	dbg("sdvb: starting");
	return 0;
}

static int sdvb_stop(DVB_t *dev)
{
	if (ioctl(dev->fd, DMX_STOP, 0) != 0)
		return -1;
	dbg("sdvb: stoping");
	return 0;
}

static int _dvb_dequeue_read(DVB_t *dev, void **mem, size_t *bytesused, int *flags)
{
	FrameBuffer_t *buffer = NULL;
	for (int i = 0; i < dev->nbuffers; i++)
	{
		if (dev->buffers[i].state == queued)
		{
			buffer = &dev->buffers[i];
			break;
		}
	}
	if (buffer == NULL)
	{
		/// all the buffers are used by the next device, the data stay into the demux
		errno = EAGAIN;
		return -1;
	}
	ssize_t length = read(dev->fd, buffer->mem, dev->framesize);
	if (length < 0 && errno == EOVERFLOW)
	{
		/// the demux buffer was full, some packets are lost, the next read restarts
		warn("sdvb: demux buffer overflow");
		length = read(dev->fd, buffer->mem, dev->framesize);
	}
	if (length <= 0)
	{
		if (length == 0)
			errno = EAGAIN;
		return -1;
	}
	buffer->state = dequeued;
	if (bytesused)
		*bytesused = length;
	if (flags)
		*flags = 0;
	if (mem)
		*mem = buffer->mem;
	return buffer->id;
}

static int sdvb_dequeue(DVB_t *dev, void **mem, size_t *bytesused, int *flags)
{
	if (dev->mode & MODE_READPACKET)
		return _dvb_dequeue_read(dev, mem, bytesused, flags);
	struct dmx_buffer buffer = {0};
	if (ioctl(dev->fd, DMX_DQBUF, &buffer) != 0)
		return -1;
	if (bytesused)
		*bytesused = buffer.bytesused;
	if (flags)
		*flags = buffer.flags;
	if (mem && dev->buffers[buffer.index].mem)
	{
		*mem = dev->buffers[buffer.index].mem;
	}
	return buffer.index;
}

static int sdvb_queue(DVB_t *dev, int index, void *mem, size_t bytesused, int flags)
{
	if (dev->mode & MODE_READPACKET)
	{
		if (index < 0 || index >= dev->nbuffers)
			return -1;
		/// the buffer is free again for the next read
		dev->buffers[index].state = queued;
		return 0;
	}
	struct dmx_buffer buffer = {0};
	buffer.index = index;
	buffer.bytesused = bytesused;
	buffer.flags = flags;
	if (ioctl(dev->fd, DMX_QBUF, &buffer) != 0)
		return -1;
	return 0;
}

static void sdvb_destroy(DVB_t *dev)
{
	if (dev->fe >= 0)
		close(dev->fe);
	free(dev->frontend);
	for (int i = 0; i < dev->nbuffers && (dev->mode & MODE_READPACKET); i++)
		free(dev->buffers[i].mem);
	close(dev->fd);
	free(dev);
}

static DeviceConf_t * sdvb_createconfig(const char *name)
{
	DVBConfig_t *devconfig = NULL;
	devconfig = calloc(1, sizeof(DVBConfig_t));
	devconfig->device = sdvb_defaultdevice;
#ifdef HAVE_JANSSON
	devconfig->parent.ops.loadconfiguration = sdvb_loadjsonconfiguration;
#endif
	return (DeviceConf_t *)devconfig;
}

#ifdef HAVE_JANSSON
static int _dvb_loadjsonvalue(DVB_t *dev, const char *name, uint32_t id, json_t *jvalue)
{
	if (name && !strcasecmp("pid", name))
	{
		if (!json_is_integer(jvalue))
			return -1;
		dev->pid = json_integer_value(jvalue) & 0xFFFF;
		return 1;
	}
	const _DVBProperty_t *property = _dvb_findproperty(name, id);
	uint32_t cmd = property ? property->cmd : id;
	if (cmd == 0 || cmd == DTV_CLEAR || cmd == DTV_TUNE || cmd >= DTV_IOCTL_MAX_MSGS)
		return 0;
	uint32_t value = 0;
	if (json_is_integer(jvalue))
		value = json_integer_value(jvalue);
	else if (json_is_boolean(jvalue) && property && property->values)
		value = property->values[json_is_true(jvalue) ? 0 : 1].value;
	else if (json_is_boolean(jvalue))
		value = json_is_true(jvalue);
	else if (json_is_string(jvalue) && property && property->values)
	{
		const char *string = json_string_value(jvalue);
		const _DVBValue_t *entry = property->values;
		for (; entry->name && strcasecmp(entry->name, string); entry++);
		if (entry->name == NULL)
		{
			err("sdvb: %s value %s unknown", property->name, string);
			return -1;
		}
		value = entry->value;
	}
	else
	{
		err("sdvb: control %s bad value", property ? property->name : "");
		return -1;
	}
	dbg("sdvb: property %u = %u", cmd, value);
	if (_dvb_setproperty(dev, cmd, value) < 0)
		return -1;
	return 1;
}

static int _dvb_loadjsoncontrol(DVB_t *dev, json_t *control)
{
	json_t *jdisable = json_object_get(control, "disable");
	if (json_is_true(jdisable))
		return 0;
	json_t *jrdonly = json_object_get(control, "read-only");
	if (json_is_true(jrdonly))
		return 0;
	json_t *jvalue = json_object_get(control, "value");
	if (jvalue == NULL)
		return 0;
	json_t *jname = json_object_get(control, "name");
	if (json_is_string(jname))
		return _dvb_loadjsonvalue(dev, json_string_value(jname), 0, jvalue);
	json_t *jid = json_object_get(control, "id");
	if (json_is_integer(jid))
		return _dvb_loadjsonvalue(dev, NULL, json_integer_value(jid), jvalue);
	return 0;
}

static int _dvb_loadjsoncontrols(DVB_t *dev, json_t *jcontrols)
{
	int ret = 0;
	if (json_is_array(jcontrols))
	{
		size_t index = 0;
		json_t *control = NULL;
		json_array_foreach(jcontrols, index, control)
		{
			if (_dvb_loadjsoncontrol(dev, control) < 0)
				ret = -1;
		}
	}
	else if (json_is_object(jcontrols))
	{
		const char *name = NULL;
		json_t *jvalue = NULL;
		json_object_foreach(jcontrols, name, jvalue)
		{
			if (_dvb_loadjsonvalue(dev, name, 0, jvalue) < 0)
				ret = -1;
		}
	}
	return ret;
}

static int sdvb_loadjsonsettings(DVB_t *dev, void *entry)
{
	json_t *jconfig = entry;
	json_t *disable = json_object_get(jconfig, "disable");
	if (json_is_true(disable))
		return -1;

	json_t *jcontrols = json_object_get(jconfig,"controls");
	if (jcontrols && (json_is_array(jcontrols) || json_is_object(jcontrols)))
	{
		jconfig = jcontrols;
	}
	uint16_t pid = dev->pid;
	int ret = _dvb_loadjsoncontrols(dev, jconfig);
	if (_dvb_tune(dev) < 0)
		ret = -1;
	if (dev->pid != pid)
		_dvb_changepid(dev, dev->pid);
	return ret;
}

static int sdvb_loadjsonconfiguration(void *arg, void *entry)
{
	json_t *jconfig = entry;

	DVBConfig_t *config = (DVBConfig_t *)arg;
	json_t *device = json_object_get(jconfig, "device");
	if (device && json_is_string(device))
	{
		const char *value = json_string_value(device);
		config->device = value;
	}
	json_t *type = json_object_get(jconfig, "subtype");
	if (type && json_is_string(type))
	{
		const char *value = json_string_value(type);
		if (value && ! strcasecmp(value, "DVB_T"))
			config->type = DVB_T;
		if (value && ! strcasecmp(value, "DVB_S"))
			config->type = DVB_S;
		if (value && ! strcasecmp(value, "DVB_N"))
			config->type = DVB_N;
	}
	json_t *frontend = json_object_get(jconfig, "frontend");
	if (frontend && json_is_string(frontend))
	{
		config->frontend = json_string_value(frontend);
	}
	json_t *pid = json_object_get(jconfig, "pid");
	if (pid && json_is_integer(pid))
	{
		config->pid = json_integer_value(pid) & 0xFFFF;
	}
	json_t *definition = json_object_get(jconfig, "definition");
	sconfig_loaddefinition(&config->parent, definition);
	return 0;
}
#endif

const FastVideoDevice_ops_t sdvb_ops = {
	.name = "dvb",
	.createconfig = sdvb_createconfig,
	.create = (FastVideoDevice_create_t)sdvb_create,
	.duplicate = (FastVideoDevice_duplicate_t)NULL,
	.loadsettings = (FastVideoDevice_loadsettings_t)sdvb_loadjsonsettings,
	.requestbuffer = (FastVideoDevice_requestbuffer_t)sdvb_requestbuffer,
	.eventfd = (FastVideoDevice_eventfd_t)sdvb_fd,
	.start = (FastVideoDevice_start_t)sdvb_start,
	.stop = (FastVideoDevice_stop_t)sdvb_stop,
	.dequeue = (FastVideoDevice_dequeue_t)sdvb_dequeue,
	.queue = (FastVideoDevice_queue_t)sdvb_queue,
	.destroy = (FastVideoDevice_destroy_t)sdvb_destroy,
};

#include <dlfcn.h>

static void __attribute__ ((constructor)) sdvd_init()
{
	fastvideodevice_ops_append_t _fastvideodevice_ops_append;
	void *hdl = dlopen(NULL, RTLD_NOW);
	_fastvideodevice_ops_append = dlsym(hdl, "fastvideodevice_ops_append");
	if (_fastvideodevice_ops_append)
	{
		_fastvideodevice_ops_append(&sdvb_ops);
	}
}
