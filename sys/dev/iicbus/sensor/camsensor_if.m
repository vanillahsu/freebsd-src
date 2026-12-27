#-
# SPDX-License-Identifier: BSD-2-Clause
#

#
# Interface between the driver of a camera receiver and the one of an image
# sensor.  All methods may sleep.  The sensor does its own locking, as controls
# can be set at any time, also while a stream is started or stopped.
#

#include <sys/bus.h>
#include <dev/iicbus/sensor/camsensor.h>

INTERFACE camsensor;

# Power the sensor on, check that it answers, and power it off again.  To be
# called once before anything else, but not before the regulators are there.
METHOD int probe_hw {
	device_t	dev;
};

# Describe a mode.  Returns EINVAL after the last one.
METHOD int get_mode {
	device_t		 dev;
	u_int			 index;
	struct camsensor_mode	*mode;
};

# Power on and start to send frames.  The receiver has to be ready.  The sensor
# is off again if this fails.
METHOD int start {
	device_t	dev;
	u_int		index;
};

# Stop to send frames and power off.
METHOD void stop {
	device_t	dev;
};

# As in video(4).  Values are kept while the sensor is off.
METHOD int query_control {
	device_t			 dev;
	struct video_control_desc	*desc;
};

METHOD int get_control {
	device_t		 dev;
	struct video_control	*control;
};

METHOD int set_control {
	device_t			 dev;
	const struct video_control	*control;
};
