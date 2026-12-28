#-
# SPDX-License-Identifier: BSD-2-Clause
#

#
# Interface between the driver of a camera receiver and the one of a lens that
# can be moved.  All methods may sleep.  The lens does its own locking, as
# controls can be set at any time, also while it is started or stopped.
#

#include <sys/bus.h>
#include <dev/video/video.h>

INTERFACE camlens;

# Power the lens on, check that it answers, and power it off again.  To be
# called once before anything else, but not before the regulators are there.
METHOD int probe_hw {
	device_t	dev;
};

# Power on and move to the position that was set.  The lens is off again if
# this fails.
METHOD int start {
	device_t	dev;
};

# Move to the resting position and power off.  Does nothing if it is off.
METHOD void stop {
	device_t	dev;
};

# As in video(4).  Values are kept while the lens is off.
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
