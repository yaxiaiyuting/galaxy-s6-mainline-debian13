/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Userspace ABI for Samsung Exynos7420 Validity/Synaptics VFS7xxx (/dev/vfsspi)
 * Matches stock vendor drivers/fingerprint/vfs7xxx.h and libbauthserver.so.
 */
#ifndef _VFS7XXX_UAPI_H_
#define _VFS7XXX_UAPI_H_

#include <linux/ioctl.h>
#include <linux/types.h>

#define VFSSPI_IOCTL_MAGIC 'k'

struct vfsspi_ioctl_register_signal {
	__s32 user_pid;
	__s32 signal_id;
};

/*
 * Note: Stock Samsung user-space (libbauthserver.so) encodes several ioctl
 * command numbers with sizeof(unsigned int) == 4 even when the underlying
 * payload is unsigned short (2 bytes) or vfsspi_ioctl_register_signal (8 bytes).
 * Keep the exact numeric command values for binary ABI compatibility.
 */
#define VFSSPI_IOCTL_DEVICE_RESET             _IO(VFSSPI_IOCTL_MAGIC, 2)
#define VFSSPI_IOCTL_SET_CLK                  _IOW(VFSSPI_IOCTL_MAGIC, 3, unsigned int)
#define VFSSPI_IOCTL_REGISTER_DRDY_SIGNAL     _IOW(VFSSPI_IOCTL_MAGIC, 5, unsigned int)
#define VFSSPI_IOCTL_SET_DRDY_INT             _IOW(VFSSPI_IOCTL_MAGIC, 8, unsigned int)
#define VFSSPI_IOCTL_DEVICE_SUSPEND           _IO(VFSSPI_IOCTL_MAGIC, 9)
#define VFSSPI_IOCTL_POWER_ON                 _IO(VFSSPI_IOCTL_MAGIC, 13)
#define VFSSPI_IOCTL_POWER_OFF                _IO(VFSSPI_IOCTL_MAGIC, 14)
#define VFSSPI_IOCTL_DISABLE_SPI_CLOCK        _IO(VFSSPI_IOCTL_MAGIC, 15)
#define VFSSPI_IOCTL_SET_SPI_CONFIGURATION    _IO(VFSSPI_IOCTL_MAGIC, 16)
#define VFSSPI_IOCTL_RESET_SPI_CONFIGURATION  _IO(VFSSPI_IOCTL_MAGIC, 17)
#define VFSSPI_IOCTL_GET_SENSOR_ORIENT_V18    _IOR(VFSSPI_IOCTL_MAGIC, 18, unsigned int)
#define VFSSPI_IOCTL_CPU_SPEEDUP              _IOW(VFSSPI_IOCTL_MAGIC, 19, unsigned int)
#define VFSSPI_IOCTL_SET_SENSOR_TYPE          _IOW(VFSSPI_IOCTL_MAGIC, 20, unsigned int)
#define VFSSPI_IOCTL_SET_LOCKSCREEN           _IOW(VFSSPI_IOCTL_MAGIC, 22, unsigned int)
#define VFSSPI_IOCTL_POWER_CONTROL            _IOW(VFSSPI_IOCTL_MAGIC, 23, unsigned int)
#define VFSSPI_IOCTL_GET_SENSOR_ORIENT        _IOR(VFSSPI_IOCTL_MAGIC, 24, unsigned int)

#endif /* _VFS7XXX_UAPI_H_ */
