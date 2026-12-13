/*
 * fmifs Unix interface definitions
 *
 * Copyright 2026 Kelvin Yuli Andrian
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>

#include "windef.h"
#include "winbase.h"
#include "ntstatus.h"
#include "winternl.h"
#include "wine/unixlib.h"

/* NOTE: this struct is shared between the PE side and the Unix side
 * (including WoW64), so it must not contain pointers or types whose
 * size/alignment differ between 32-bit and 64-bit code. 64-bit values
 * are passed as lo/hi 32-bit halves. */
struct format_volume_params
{
    char     filesystem[16];       /* "NTFS", "FAT32", "exFAT", ... */
    char     label[64];            /* volume label, UTF-8, may be "" */
    char     serial[64];           /* disk serial if known, else "" */
    char     drive_letter;         /* 'A'..'Z' or 0 if unknown */
    char     reserved[3];
    unsigned int cluster_size;     /* bytes, 0 = default */
    unsigned int quick;            /* 1 = quick format */
    unsigned int disk_number;      /* physical drive index or (unsigned)-1 */
    unsigned int starting_offset_lo;
    unsigned int starting_offset_hi;
    unsigned int extent_length_lo;
    unsigned int extent_length_hi;
};

enum fmifs_unix_funcs
{
    unix_format_volume,
    unix_funcs_count
};
