/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _BME280_H_
#define _BME280_H_

/* ioctl interface shared between kernel driver and userspace */
#define BME280_IOC_MAGIC        'B'
#define BME280_IOCTL_GET_TEMP   _IOR(BME280_IOC_MAGIC, 0, int)
#define BME280_IOCTL_GET_PRESS  _IOR(BME280_IOC_MAGIC, 1, int)
#define BME280_IOCTL_GET_HUM    _IOR(BME280_IOC_MAGIC, 2, int)

#endif /* _BME280_H_ */
