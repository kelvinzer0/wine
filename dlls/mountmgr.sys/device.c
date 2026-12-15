/*
 * Dynamic devices support
 *
 * Copyright 2006 Alexandre Julliard
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <assert.h>
#include <ctype.h>
#include <errno.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>

#include "mountmgr.h"
#include "winreg.h"
#include "winnls.h"
#include "winuser.h"
#include "dbt.h"
#include "unixlib.h"

#include "wine/list.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(mountmgr);

#define MAX_DOS_DRIVES 26
#define MAX_PORTS 256

static const WCHAR drive_types[][8] =
{
    L"",        /* DEVICE_UNKNOWN */
    L"",        /* DEVICE_HARDDISK */
    L"hd",      /* DEVICE_HARDDISK_VOL */
    L"floppy",  /* DEVICE_FLOPPY */
    L"cdrom",   /* DEVICE_CDROM */
    L"cdrom",   /* DEVICE_DVD */
    L"network", /* DEVICE_NETWORK */
    L"ramdisk"  /* DEVICE_RAMDISK */
};

enum fs_type
{
    FS_ERROR,    /* error accessing the device */
    FS_UNKNOWN,  /* unknown file system */
    FS_FAT1216,
    FS_FAT32,
    FS_ISO9660,
    FS_UDF       /* For reference [E] = Ecma-167.pdf, [U] = udf260.pdf */
};

/* struct disk_device represents any drive or filesystem (partition).
 * It differs from struct volume in two respects:
 *
 * - struct volume *only* represents filesystems. A whole physical drive has
 *   only a struct disk_device. Anything with an actual filesystem has both a
 *   struct disk_device and a struct volume, linked to each other.
 *
 * - struct disk_device is allocated as the DeviceExtension for the ntoskrnl
 *   device object. struct volume is allocated by us and we expect the pointer
 *   to remain stable in various places.
 *   Note that we can recreate the NT device in response to
 *   IOCTL_MOUNTMGR_DEFINE_UNIX_DRIVE if the type of device is changed
 *   (e.g. from hard disk to CD-ROM, which necessitates a differently
 *   named NT device), which means that the disk_device is reallocated.
 */

struct disk_device
{
    enum device_type      type;        /* drive type */
    DEVICE_OBJECT        *dev_obj;     /* disk device allocated for this volume */
    UNICODE_STRING        name;        /* device name */
    UNICODE_STRING        symlink;     /* device symlink if any */
    STORAGE_DEVICE_NUMBER devnum;      /* device number info */
    char                 *unix_device; /* unix device path */
    char                 *disk_serial; /* disk serial number */
    struct volume        *volume;      /* associated volume */
    unsigned int          lock_count;  /* FSCTL_LOCK_VOLUME nesting count */
};

struct volume
{
    struct list           entry;       /* entry in volumes list */
    struct disk_device   *device;      /* disk device */
    char                 *udi;         /* unique identifier for dynamic volumes */
    unsigned int          ref;         /* ref count */
    char                 *unix_mount;  /* unix mount point path */
    GUID                  guid;        /* volume uuid */
    struct mount_point   *mount;       /* Volume{xxx} mount point */
    WCHAR                 label[256];  /* volume label */
    DWORD                 serial;      /* volume serial number */
    enum fs_type          fs_type;     /* file system type */
};

struct dos_drive
{
    struct list           entry;       /* entry in drives list */
    struct volume        *volume;      /* volume for this drive */
    int                   drive;       /* drive letter (0 = A: etc.) */
    struct mount_point   *mount;       /* DosDevices mount point */
};

static struct list drives_list = LIST_INIT(drives_list);
static struct list volumes_list = LIST_INIT(volumes_list);

static DRIVER_OBJECT *disk_driver;
static DRIVER_OBJECT *serial_driver;
static DRIVER_OBJECT *parallel_driver;

static CRITICAL_SECTION device_section;
static CRITICAL_SECTION_DEBUG critsect_debug =
{
    0, 0, &device_section,
    { &critsect_debug.ProcessLocksList, &critsect_debug.ProcessLocksList },
      0, 0, { (DWORD_PTR)(__FILE__ ": device_section") }
};
static CRITICAL_SECTION device_section = { &critsect_debug, -1, 0, 0, 0, 0 };

static const GUID *get_default_uuid( int letter )
{
    static GUID guid;

    guid.Data4[7] = 'A' + letter;
    return &guid;
}

/* send notification about a change to a given drive */
static void send_notify( int drive, int code )
{
    DEV_BROADCAST_VOLUME info;

    info.dbcv_size       = sizeof(info);
    info.dbcv_devicetype = DBT_DEVTYP_VOLUME;
    info.dbcv_reserved   = 0;
    info.dbcv_unitmask   = 1 << drive;
    info.dbcv_flags      = DBTF_MEDIA;
    BroadcastSystemMessageW( BSF_FORCEIFHUNG|BSF_QUERY, NULL,
                             WM_DEVICECHANGE, code, (LPARAM)&info );
}

#define BLOCK_SIZE 2048
#define SUPERBLOCK_SIZE BLOCK_SIZE

#define CDFRAMES_PERSEC         75
#define CDFRAMES_PERMIN         (CDFRAMES_PERSEC * 60)
#define FRAME_OF_ADDR(a)        ((a)[1] * CDFRAMES_PERMIN + (a)[2] * CDFRAMES_PERSEC + (a)[3])
#define FRAME_OF_TOC(toc, idx)  FRAME_OF_ADDR((toc)->TrackData[(idx) - (toc)->FirstTrack].Address)

#define GETWORD(buf,off)  MAKEWORD(buf[(off)],buf[(off+1)])
#define GETLONG(buf,off)  MAKELONG(GETWORD(buf,off),GETWORD(buf,off+2))

/* get the label by reading it from a file at the root of the filesystem */
static void get_filesystem_label( struct volume *volume )
{
    char buffer[256], *p;
    ULONG size = sizeof(buffer);
    struct read_volume_file_params params = { volume->unix_mount, ".windows-label", buffer, &size };

    volume->label[0] = 0;
    if (!volume->unix_mount) return;
    if (MOUNTMGR_CALL( read_volume_file, &params )) return;

    p = buffer + size;
    while (p > buffer && (p[-1] == ' ' || p[-1] == '\r' || p[-1] == '\n')) p--;
    *p = 0;
    if (!MultiByteToWideChar( CP_UNIXCP, 0, buffer, -1, volume->label, ARRAY_SIZE(volume->label) ))
        volume->label[ARRAY_SIZE(volume->label) - 1] = 0;
}

/* get the serial number by reading it from a file at the root of the filesystem */
static void get_filesystem_serial( struct volume *volume )
{
    char buffer[32];
    ULONG size = sizeof(buffer);
    struct read_volume_file_params params = { volume->unix_mount, ".windows-serial", buffer, &size };

    volume->serial = 0;
    if (!volume->unix_mount) return;
    if (MOUNTMGR_CALL( read_volume_file, &params )) return;

    buffer[size] = 0;
    volume->serial = strtoul( buffer, NULL, 16 );
}


/******************************************************************
 *		VOLUME_FindCdRomDataBestVoldesc
 */
static DWORD VOLUME_FindCdRomDataBestVoldesc( HANDLE handle )
{
    BYTE cur_vd_type, max_vd_type = 0;
    BYTE buffer[0x800];
    DWORD size, offs, best_offs = 0, extra_offs = 0;

    for (offs = 0x8000; offs <= 0x9800; offs += 0x800)
    {
        /* if 'CDROM' occurs at position 8, this is a pre-iso9660 cd, and
         * the volume label is displaced forward by 8
         */
        if (SetFilePointer( handle, offs, NULL, FILE_BEGIN ) != offs) break;
        if (!ReadFile( handle, buffer, sizeof(buffer), &size, NULL )) break;
        if (size != sizeof(buffer)) break;
        /* check for non-ISO9660 signature */
        if (!memcmp( buffer + 11, "ROM", 3 )) extra_offs = 8;
        cur_vd_type = buffer[extra_offs];
        if (cur_vd_type == 0xff) /* voldesc set terminator */
            break;
        if (cur_vd_type > max_vd_type)
        {
            max_vd_type = cur_vd_type;
            best_offs = offs + extra_offs;
        }
    }
    return best_offs;
}


/***********************************************************************
 *           VOLUME_ReadFATSuperblock
 */
static enum fs_type VOLUME_ReadFATSuperblock( HANDLE handle, BYTE *buff )
{
    DWORD size;

    /* try a fixed disk, with a FAT partition */
    if (SetFilePointer( handle, 0, NULL, FILE_BEGIN ) != 0 ||
        !ReadFile( handle, buff, SUPERBLOCK_SIZE, &size, NULL ))
    {
        if (GetLastError() == ERROR_BAD_DEV_TYPE) return FS_UNKNOWN;  /* not a real device */
        return FS_ERROR;
    }

    if (size < SUPERBLOCK_SIZE) return FS_UNKNOWN;

    /* FIXME: do really all FAT have their name beginning with
     * "FAT" ? (At least FAT12, FAT16 and FAT32 have :)
     */
    if (!memcmp(buff+0x36, "FAT", 3) || !memcmp(buff+0x52, "FAT", 3))
    {
        /* guess which type of FAT we have */
        int reasonable;
        unsigned int sectors,
                     sect_per_fat,
                     total_sectors,
                     num_boot_sectors,
                     num_fats,
                     num_root_dir_ents,
                     bytes_per_sector,
                     sectors_per_cluster,
                     nclust;
        sect_per_fat = GETWORD(buff, 0x16);
        if (!sect_per_fat) sect_per_fat = GETLONG(buff, 0x24);
        total_sectors = GETWORD(buff, 0x13);
        if (!total_sectors)
            total_sectors = GETLONG(buff, 0x20);
        num_boot_sectors = GETWORD(buff, 0x0e);
        num_fats =  buff[0x10];
        num_root_dir_ents = GETWORD(buff, 0x11);
        bytes_per_sector = GETWORD(buff, 0x0b);
        sectors_per_cluster = buff[0x0d];
        /* check if the parameters are reasonable and will not cause
         * arithmetic errors in the calculation */
        reasonable = num_boot_sectors < total_sectors &&
                     num_fats < 16 &&
                     bytes_per_sector >= 512 && bytes_per_sector % 512 == 0 &&
                     sectors_per_cluster >= 1;
        if (!reasonable) return FS_UNKNOWN;
        sectors =  total_sectors - num_boot_sectors - num_fats * sect_per_fat -
            (num_root_dir_ents * 32 + bytes_per_sector - 1) / bytes_per_sector;
        nclust = sectors / sectors_per_cluster;
        if ((buff[0x42] == 0x28 || buff[0x42] == 0x29) &&
                !memcmp(buff+0x52, "FAT", 3)) return FS_FAT32;
        if (nclust < 65525)
        {
            if ((buff[0x26] == 0x28 || buff[0x26] == 0x29) &&
                    !memcmp(buff+0x36, "FAT", 3))
                return FS_FAT1216;
        }
    }
    return FS_UNKNOWN;
}


/***********************************************************************
 *           VOLUME_ReadCDBlock
 */
static BOOL VOLUME_ReadCDBlock( HANDLE handle, BYTE *buff, INT offs )
{
    DWORD size, whence = offs >= 0 ? FILE_BEGIN : FILE_END;

    if (SetFilePointer( handle, offs, NULL, whence ) != offs ||
        !ReadFile( handle, buff, SUPERBLOCK_SIZE, &size, NULL ) ||
        size != SUPERBLOCK_SIZE)
        return FALSE;

    return TRUE;
}


/***********************************************************************
 *           VOLUME_ReadCDSuperblock
 */
static enum fs_type VOLUME_ReadCDSuperblock( HANDLE handle, BYTE *buff )
{
    int i;
    DWORD offs;

    /* Check UDF first as UDF and ISO9660 structures can coexist on the same medium
     *  Starting from sector 16, we may find :
     *  - a CD-ROM Volume Descriptor Set (ISO9660) containing one or more Volume Descriptors
     *  - an Extended Area (UDF) -- [E] 2/8.3.1 and [U] 2.1.7
     *  There is no explicit end so read 16 sectors and then give up */
    for( i=16; i<16+16; i++)
    {
        if (!VOLUME_ReadCDBlock(handle, buff, i*BLOCK_SIZE))
            continue;

        /* We are supposed to check "BEA01", "NSR0x" and "TEA01" IDs + verify tag checksum
         *  but we assume the volume is well-formatted */
        if (!memcmp(&buff[1], "BEA01", 5)) return FS_UDF;
    }

    offs = VOLUME_FindCdRomDataBestVoldesc( handle );
    if (!offs) return FS_UNKNOWN;

    if (!VOLUME_ReadCDBlock(handle, buff, offs))
        return FS_ERROR;

    /* check for the iso9660 identifier */
    if (!memcmp(&buff[1], "CD001", 5)) return FS_ISO9660;
    return FS_UNKNOWN;
}


/**************************************************************************
 *                        UDF_Find_PVD
 * Find the Primary Volume Descriptor
 */
static BOOL UDF_Find_PVD( HANDLE handle, BYTE pvd[] )
{
    unsigned int i;
    DWORD offset;
    INT locations[] = { 256, -1, -257, 512 };

    for(i=0; i<ARRAY_SIZE(locations); i++)
    {
        if (!VOLUME_ReadCDBlock(handle, pvd, locations[i]*BLOCK_SIZE))
            return FALSE;

        /* Tag Identifier of Anchor Volume Descriptor Pointer is 2 -- [E] 3/10.2.1 */
        if (pvd[0]==2 && pvd[1]==0)
        {
            /* Tag location (Uint32) at offset 12, little-endian */
            offset  = pvd[20 + 0];
            offset |= pvd[20 + 1] << 8;
            offset |= pvd[20 + 2] << 16;
            offset |= pvd[20 + 3] << 24;
            offset *= BLOCK_SIZE;

            if (!VOLUME_ReadCDBlock(handle, pvd, offset))
                return FALSE;

            /* Check for the Primary Volume Descriptor Tag Id -- [E] 3/10.1.1 */
            if (pvd[0]!=1 || pvd[1]!=0)
                return FALSE;

            /* 8 or 16 bits per character -- [U] 2.1.1 */
            if (!(pvd[24]==8 || pvd[24]==16))
                return FALSE;

            return TRUE;
        }
    }

    return FALSE;
}


/**************************************************************************
 *                              VOLUME_GetSuperblockLabel
 */
static void VOLUME_GetSuperblockLabel( struct volume *volume, HANDLE handle, const BYTE *superblock )
{
    const BYTE *label_ptr = NULL;
    DWORD label_len;
    BYTE pvd[BLOCK_SIZE];

    switch (volume->fs_type)
    {
    case FS_ERROR:
        label_len = 0;
        break;
    case FS_UNKNOWN:
        get_filesystem_label( volume );
        return;
    case FS_FAT1216:
        label_ptr = superblock + 0x2b;
        label_len = 11;
        break;
    case FS_FAT32:
        label_ptr = superblock + 0x47;
        label_len = 11;
        break;
    case FS_ISO9660:
        {
            BYTE ver = superblock[0x5a];

            if (superblock[0x58] == 0x25 && superblock[0x59] == 0x2f &&  /* Unicode ID */
                ((ver == 0x40) || (ver == 0x43) || (ver == 0x45)))
            { /* yippee, unicode */
                unsigned int i;

                for (i = 0; i < 16; i++)
                    volume->label[i] = (superblock[40+2*i] << 8) | superblock[41+2*i];
                volume->label[i] = 0;
                while (i && volume->label[i-1] == ' ') volume->label[--i] = 0;
                return;
            }
            label_ptr = superblock + 40;
            label_len = 32;
            break;
        }
    case FS_UDF:
        if(!UDF_Find_PVD(handle, pvd))
        {
            label_len = 0;
            break;
        }

        /* [E] 3/10.1.4 and [U] 2.1.1 */
        if(pvd[24]==8)
        {
            label_ptr = pvd + 24 + 1;
            label_len = pvd[24+32-1];
            break;
        }
        else
        {
            unsigned int i;

            label_len = 1 + pvd[24+32-1];
            for (i = 0; i < label_len; i += 2)
                volume->label[i/2] = (pvd[24+1+i] << 8) | pvd[24+1+i+1];
            volume->label[label_len] = 0;
            return;
        }
    }
    if (label_len) RtlMultiByteToUnicodeN( volume->label, sizeof(volume->label) - sizeof(WCHAR),
                                           &label_len, (const char *)label_ptr, label_len );
    label_len /= sizeof(WCHAR);
    volume->label[label_len] = 0;
    while (label_len && volume->label[label_len-1] == ' ') volume->label[--label_len] = 0;
}


/**************************************************************************
 *                              UDF_Find_FSD_Sector
 * Find the File Set Descriptor used to compute the serial of a UDF volume
 */
static int UDF_Find_FSD_Sector( HANDLE handle, BYTE block[] )
{
    int i, PVD_sector, PD_sector, PD_length;

    if(!UDF_Find_PVD(handle,block))
        goto default_sector;

    /* Retrieve the tag location of the PVD -- [E] 3/7.2 */
    PVD_sector  = block[12 + 0];
    PVD_sector |= block[12 + 1] << 8;
    PVD_sector |= block[12 + 2] << 16;
    PVD_sector |= block[12 + 3] << 24;

    /* Find the Partition Descriptor */
    for(i=PVD_sector+1; ; i++)
    {
        if(!VOLUME_ReadCDBlock(handle, block, i*BLOCK_SIZE))
            goto default_sector;

        /* Partition Descriptor Tag Id -- [E] 3/10.5.1 */
        if(block[0]==5 && block[1]==0)
            break;

        /* Terminating Descriptor Tag Id -- [E] 3/10.9.1 */
        if(block[0]==8 && block[1]==0)
            goto default_sector;
    }

    /* Find the partition starting location -- [E] 3/10.5.8 */
    PD_sector  = block[188 + 0];
    PD_sector |= block[188 + 1] << 8;
    PD_sector |= block[188 + 2] << 16;
    PD_sector |= block[188 + 3] << 24;

    /* Find the partition length -- [E] 3/10.5.9 */
    PD_length  = block[192 + 0];
    PD_length |= block[192 + 1] << 8;
    PD_length |= block[192 + 2] << 16;
    PD_length |= block[192 + 3] << 24;

    for(i=PD_sector; i<PD_sector+PD_length; i++)
    {
        if(!VOLUME_ReadCDBlock(handle, block, i*BLOCK_SIZE))
            goto default_sector;

        /* File Set Descriptor Tag Id -- [E] 3/14.1.1 */
        if(block[0]==0 && block[1]==1)
            return i;
    }

default_sector:
    WARN("FSD sector not found, serial may be incorrect\n");
    return 257;
}


/**************************************************************************
 *                              VOLUME_GetSuperblockSerial
 */
static void VOLUME_GetSuperblockSerial( struct volume *volume, HANDLE handle, const BYTE *superblock )
{
    int FSD_sector;
    BYTE block[BLOCK_SIZE];

    switch (volume->fs_type)
    {
    case FS_ERROR:
        break;
    case FS_UNKNOWN:
        get_filesystem_serial( volume );
        break;
    case FS_FAT1216:
        volume->serial = GETLONG( superblock, 0x27 );
        break;
    case FS_FAT32:
        volume->serial = GETLONG( superblock, 0x43 );
        break;
    case FS_UDF:
        FSD_sector = UDF_Find_FSD_Sector(handle, block);
        if (!VOLUME_ReadCDBlock(handle, block, FSD_sector*BLOCK_SIZE))
            break;
        superblock = block;
        /* fallthrough */
    case FS_ISO9660:
        {
            BYTE sum[4];
            int i;

            sum[0] = sum[1] = sum[2] = sum[3] = 0;
            for (i = 0; i < 2048; i += 4)
            {
                /* DON'T optimize this into DWORD !! (breaks overflow) */
                sum[0] += superblock[i+0];
                sum[1] += superblock[i+1];
                sum[2] += superblock[i+2];
                sum[3] += superblock[i+3];
            }
            /*
             * OK, another braindead one... argh. Just believe it.
             * Me$$ysoft chose to reverse the serial number in NT4/W2K.
             * It's true and nobody will ever be able to change it.
             */
            if ((GetVersion() & 0x80000000) || volume->fs_type == FS_UDF)
                volume->serial = (sum[3] << 24) | (sum[2] << 16) | (sum[1] << 8) | sum[0];
            else
                volume->serial = (sum[0] << 24) | (sum[1] << 16) | (sum[2] << 8) | sum[3];
        }
    }
}


/**************************************************************************
 *                              VOLUME_GetAudioCDSerial
 */
static DWORD VOLUME_GetAudioCDSerial( const CDROM_TOC *toc )
{
    DWORD serial = 0;
    int i;

    for (i = 0; i <= toc->LastTrack - toc->FirstTrack; i++)
        serial += ((toc->TrackData[i].Address[1] << 16) |
                   (toc->TrackData[i].Address[2] << 8) |
                   toc->TrackData[i].Address[3]);

    /*
     * dwStart, dwEnd collect the beginning and end of the disc respectively, in
     * frames.
     * There it is collected for correcting the serial when there are less than
     * 3 tracks.
     */
    if (toc->LastTrack - toc->FirstTrack + 1 < 3)
    {
        DWORD dwStart = FRAME_OF_TOC(toc, toc->FirstTrack);
        DWORD dwEnd = FRAME_OF_TOC(toc, toc->LastTrack + 1);
        serial += dwEnd - dwStart;
    }
    return serial;
}


/* create the disk device for a given volume */
static NTSTATUS create_disk_device( enum device_type type, struct disk_device **device_ret, struct volume *volume )
{
    UINT i, first = 0;
    NTSTATUS status = 0;
    const WCHAR *format = NULL;
    const WCHAR *link_format = NULL;
    UNICODE_STRING name;
    DEVICE_OBJECT *dev_obj;
    struct disk_device *device;
    DEVICE_TYPE nt_type;
    ULONG characteristics = FILE_DEVICE_IS_MOUNTED;

    switch(type)
    {
    case DEVICE_UNKNOWN:
    case DEVICE_HARDDISK:
    case DEVICE_NETWORK:  /* FIXME */
        format = L"\\Device\\Harddisk%u";
        link_format = L"\\??\\PhysicalDrive%u";
        nt_type = FILE_DEVICE_DISK;
        break;
    case DEVICE_HARDDISK_VOL:
        format = L"\\Device\\HarddiskVolume%u";
        nt_type = FILE_DEVICE_DISK;
        first = 1;  /* harddisk volumes start counting from 1 */
        break;
    case DEVICE_FLOPPY:
        format = L"\\Device\\Floppy%u";
        nt_type = FILE_DEVICE_DISK;
        characteristics |= FILE_REMOVABLE_MEDIA;
        break;
    case DEVICE_CDROM:
        format = L"\\Device\\CdRom%u";
        link_format = L"\\??\\CdRom%u";
        nt_type = FILE_DEVICE_CD_ROM;
        characteristics |= FILE_REMOVABLE_MEDIA | FILE_READ_ONLY_DEVICE;
        break;
    case DEVICE_DVD:
        format = L"\\Device\\CdRom%u";
        link_format = L"\\??\\CdRom%u";
        nt_type = FILE_DEVICE_DVD;
        break;
    case DEVICE_RAMDISK:
        format = L"\\Device\\Ramdisk%u";
        nt_type = FILE_DEVICE_DISK;
        break;
    }

    name.MaximumLength = (lstrlenW(format) + 10) * sizeof(WCHAR);
    name.Buffer = RtlAllocateHeap( GetProcessHeap(), 0, name.MaximumLength );
    for (i = first; i < 32; i++)
    {
        swprintf( name.Buffer, name.MaximumLength / sizeof(WCHAR), format, i );
        name.Length = lstrlenW(name.Buffer) * sizeof(WCHAR);
        status = IoCreateDevice( disk_driver, sizeof(*device), &name, nt_type, characteristics, FALSE, &dev_obj );
        if (status != STATUS_OBJECT_NAME_COLLISION) break;
    }
    if (!status)
    {
        device = dev_obj->DeviceExtension;
        device->dev_obj        = dev_obj;
        device->name           = name;
        device->type           = type;
        device->unix_device    = NULL;
        device->lock_count     = 0;
        device->symlink.Buffer = NULL;
        device->volume         = volume;

        if (link_format)
        {
            UNICODE_STRING symlink;

            symlink.MaximumLength = (lstrlenW(link_format) + 10) * sizeof(WCHAR);
            if ((symlink.Buffer = RtlAllocateHeap( GetProcessHeap(), 0, symlink.MaximumLength )))
            {
                swprintf( symlink.Buffer, symlink.MaximumLength / sizeof(WCHAR), link_format, i );
                symlink.Length = lstrlenW(symlink.Buffer) * sizeof(WCHAR);
                if (!IoCreateSymbolicLink( &symlink, &name )) device->symlink = symlink;
            }
        }

        device->devnum.DeviceType = nt_type;

        switch (type)
        {
        case DEVICE_FLOPPY:
        case DEVICE_RAMDISK:
            device->devnum.DeviceNumber = i;
            device->devnum.PartitionNumber = ~0u;
            break;
        case DEVICE_CDROM:
            device->devnum.DeviceNumber = i;
            device->devnum.PartitionNumber = ~0u;
            break;
        case DEVICE_DVD:
            device->devnum.DeviceNumber = i;
            device->devnum.PartitionNumber = ~0u;
            break;
        case DEVICE_UNKNOWN:
        case DEVICE_HARDDISK:
        case DEVICE_NETWORK:  /* FIXME */
            device->devnum.DeviceNumber = i;
            device->devnum.PartitionNumber = 0;
            break;
        case DEVICE_HARDDISK_VOL:
            device->devnum.DeviceNumber = 0;
            device->devnum.PartitionNumber = i;
            break;
        }
        *device_ret = device;
        TRACE( "created device %s\n", debugstr_w(name.Buffer) );
    }
    else
    {
        FIXME( "IoCreateDevice %s got %lx\n", debugstr_w(name.Buffer), status );
        RtlFreeUnicodeString( &name );
    }
    return status;
}

/* delete the disk device for a given drive */
static void delete_disk_device( struct disk_device *device )
{
    TRACE( "deleting device %s\n", debugstr_w(device->name.Buffer) );
    if (device->symlink.Buffer)
    {
        IoDeleteSymbolicLink( &device->symlink );
        RtlFreeUnicodeString( &device->symlink );
    }
    free( device->unix_device );
    free( device->disk_serial );
    RtlFreeUnicodeString( &device->name );
    IoDeleteDevice( device->dev_obj );
}

/* grab another reference to a volume */
static struct volume *grab_volume( struct volume *volume )
{
    volume->ref++;
    return volume;
}

/* release a volume and delete the corresponding disk device when refcount is 0 */
static unsigned int release_volume( struct volume *volume )
{
    unsigned int ret = --volume->ref;

    if (!ret)
    {
        TRACE( "%s udi %s\n", debugstr_guid(&volume->guid), debugstr_a(volume->udi) );
        assert( !volume->udi );
        list_remove( &volume->entry );
        if (volume->mount) delete_mount_point( volume->mount );
        /* Unmount volumes this process mounted on demand. */
        if (volume->unix_mount && !strncmp( volume->unix_mount, "/run/wine-mnt/", 14 ))
        {
            struct dismount_params params = {0};

            params.unix_device = volume->device->unix_device;
            params.unix_mount = volume->unix_mount;
            MOUNTMGR_CALL( dismount, &params );
        }
        delete_disk_device( volume->device );
        free( volume->unix_mount );
        free( volume );
    }
    return ret;
}

/* set the volume udi */
static void set_volume_udi( struct volume *volume, const char *udi )
{
    if (udi)
    {
        assert( !volume->udi );
        /* having a udi means the HAL side holds an extra reference */
        if ((volume->udi = strdup( udi ))) grab_volume( volume );
    }
    else if (volume->udi)
    {
        free( volume->udi );
        volume->udi = NULL;
        release_volume( volume );
    }
}

/* create a disk volume */
static NTSTATUS create_volume( const char *udi, enum device_type type, struct volume **volume_ret )
{
    struct volume *volume;
    NTSTATUS status;

    if (!(volume = calloc( 1, sizeof(*volume) )))
        return STATUS_NO_MEMORY;

    if (!(status = create_disk_device( type, &volume->device, volume )))
    {
        if (udi) set_volume_udi( volume, udi );
        list_add_tail( &volumes_list, &volume->entry );
        *volume_ret = grab_volume( volume );
    }
    else free( volume );

    return status;
}

/* create the disk device for a given volume */
static NTSTATUS create_dos_device( struct volume *volume, const char *udi, int letter,
                                   enum device_type type, struct dos_drive **drive_ret )
{
    struct dos_drive *drive;
    NTSTATUS status;

    if (!(drive = malloc( sizeof(*drive) ))) return STATUS_NO_MEMORY;
    drive->drive = letter;
    drive->mount = NULL;

    if (volume)
    {
        if (udi) set_volume_udi( volume, udi );
        drive->volume = grab_volume( volume );
        status = STATUS_SUCCESS;
    }
    else status = create_volume( udi, type, &drive->volume );

    if (status == STATUS_SUCCESS)
    {
        list_add_tail( &drives_list, &drive->entry );
        *drive_ret = drive;
    }
    else free( drive );

    return status;
}

/* delete the disk device for a given drive */
static void delete_dos_device( struct dos_drive *drive )
{
    list_remove( &drive->entry );
    if (drive->mount) delete_mount_point( drive->mount );
    release_volume( drive->volume );
    free( drive );
}

/* find a volume that matches the parameters */
static struct volume *find_matching_volume( const char *udi, const char *unix_device,
                                            const char *mount_point, enum device_type type )
{
    struct volume *volume;
    struct disk_device *disk_device;

    LIST_FOR_EACH_ENTRY( volume, &volumes_list, struct volume, entry )
    {
        int match = 0;

        /* when we have a udi we only match drives added manually */
        if (udi && volume->udi) continue;
        /* and when we don't have a udi we only match dynamic drives */
        if (!udi && !volume->udi) continue;

        disk_device = volume->device;
        if (disk_device->type != type) continue;
        if (unix_device && disk_device->unix_device)
        {
            if (strcmp( unix_device, disk_device->unix_device )) continue;
            match++;
        }
        if (mount_point && volume->unix_mount)
        {
            if (strcmp( mount_point, volume->unix_mount )) continue;
            match++;
        }
        if (!match) continue;
        TRACE( "found matching volume %s for device %s mount %s type %u\n",
               debugstr_guid(&volume->guid), debugstr_a(unix_device), debugstr_a(mount_point), type );
        return grab_volume( volume );
    }
    return NULL;
}

static BOOL get_volume_device_info( struct volume *volume )
{
    const char *unix_device = volume->device->unix_device;
    WCHAR *name;
    HANDLE handle;
    CDROM_TOC toc;
    DWORD size;
    BYTE superblock[SUPERBLOCK_SIZE];

    if (!unix_device)
        return FALSE;

    if (MOUNTMGR_CALL( check_device_access, volume->device->unix_device )) return FALSE;

    size = 8 + strlen(unix_device) + 1;
    if (!(name = malloc( size * sizeof(WCHAR )))) return FALSE;
    wcscpy( name, L"\\\\?\\unix" );
    MultiByteToWideChar( CP_UNIXCP, 0, unix_device, -1, name + 8, size - 8 );
    handle = CreateFileW( name, GENERIC_READ | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          NULL, OPEN_EXISTING, 0, 0 );
    free( name );
    if (handle == INVALID_HANDLE_VALUE)
    {
        WARN("Failed to open %s, err %lu\n", debugstr_a(unix_device), GetLastError());
        return FALSE;
    }
    if (DeviceIoControl( handle, IOCTL_CDROM_READ_TOC, NULL, 0, &toc, sizeof(toc), &size, 0 ))
    {
        if (!(toc.TrackData[0].Control & 0x04))  /* audio track */
        {
            TRACE( "%s: found audio CD\n", debugstr_a(unix_device) );
            wcscpy( volume->label, L"Audio CD" );
            volume->serial = VOLUME_GetAudioCDSerial( &toc );
            volume->fs_type = FS_ISO9660;
            CloseHandle( handle );
            return TRUE;
        }
        volume->fs_type = VOLUME_ReadCDSuperblock( handle, superblock );
    }
    else
    {
        if(GetLastError() == ERROR_NOT_READY)
        {
            TRACE( "%s: removable drive with no inserted media\n", debugstr_a(unix_device) );
            volume->fs_type = FS_UNKNOWN;
            CloseHandle( handle );
            return TRUE;
        }

        volume->fs_type = VOLUME_ReadFATSuperblock( handle, superblock );
        if (volume->fs_type == FS_UNKNOWN) volume->fs_type = VOLUME_ReadCDSuperblock( handle, superblock );
    }

    TRACE( "%s: found fs type %d\n", debugstr_a(unix_device), volume->fs_type );
    if (volume->fs_type == FS_ERROR)
    {
        CloseHandle( handle );
        return FALSE;
    }

    VOLUME_GetSuperblockLabel( volume, handle, superblock );
    VOLUME_GetSuperblockSerial( volume, handle, superblock );

    CloseHandle( handle );
    return TRUE;
}

/* set disk serial for dos devices that reside on a given Unix device */
static void set_dos_devices_disk_serial( struct volume *volume )
{
    unsigned int devices;
    struct dos_drive *drive;
    struct get_volume_dos_devices_params params = { volume->unix_mount, &devices };

    if (!volume->device->disk_serial || !volume->unix_mount || MOUNTMGR_CALL( get_volume_dos_devices, &params ))
        return;

    LIST_FOR_EACH_ENTRY( drive, &drives_list, struct dos_drive, entry )
    {
        /* drives mapped to Unix devices already have serial set, if available */
        if (drive->volume->device->unix_device) continue;
        /* copy serial if drive resides on this Unix device */
        if (devices & (1 << drive->drive))
        {
            free( drive->volume->device->disk_serial );
            drive->volume->device->disk_serial = strdup( volume->device->disk_serial );
        }
    }
}

/* change the information for an existing volume */
static NTSTATUS set_volume_info( struct volume *volume, struct dos_drive *drive, const char *unix_device,
                                 const char *mount_point, enum device_type type, const GUID *guid,
                                 const char *label, const char *disk_serial )
{
    void *id = NULL;
    unsigned int id_len = 0;
    struct disk_device *disk_device = volume->device;
    NTSTATUS status;

    if (type != disk_device->type)
    {
        if ((status = create_disk_device( type, &disk_device, volume ))) return status;
        if (volume->mount)
        {
            delete_mount_point( volume->mount );
            volume->mount = NULL;
        }
        if (drive && drive->mount)
        {
            delete_mount_point( drive->mount );
            drive->mount = NULL;
        }
        delete_disk_device( volume->device );
        volume->device = disk_device;
    }
    else
    {
        free( disk_device->unix_device );
        free( disk_device->disk_serial );
    }
    disk_device->unix_device = strdup( unix_device );
    disk_device->disk_serial = strdup( disk_serial );

    free( volume->unix_mount );
    volume->unix_mount = strdup( mount_point );

    set_dos_devices_disk_serial( volume );

    if (!get_volume_device_info( volume ))
    {
        if (volume->device->type == DEVICE_CDROM)
            volume->fs_type = FS_ISO9660;
        else if (volume->device->type == DEVICE_DVD)
            volume->fs_type = FS_UDF;
        else
            volume->fs_type = FS_UNKNOWN;

        get_filesystem_label( volume );
        get_filesystem_serial( volume );
    }
    if (label && label[0] && !volume->label[0])
        RtlMultiByteToUnicodeN(volume->label, ARRAY_SIZE(volume->label), NULL, label, strlen(label)+1);

    TRACE("fs_type %#x, label %s, serial %08lx\n", volume->fs_type, debugstr_w(volume->label), volume->serial);

    if (guid && memcmp( &volume->guid, guid, sizeof(volume->guid) ))
    {
        volume->guid = *guid;
        if (volume->mount)
        {
            delete_mount_point( volume->mount );
            volume->mount = NULL;
        }
    }

    if (!volume->serial)
        memcpy(&volume->serial, &volume->guid.Data4[4], sizeof(DWORD));

    if (!volume->mount)
        volume->mount = add_volume_mount_point( disk_device->dev_obj, &disk_device->name, &volume->guid );
    if (drive && !drive->mount)
        drive->mount = add_dosdev_mount_point( disk_device->dev_obj, &disk_device->name, drive->drive );

    if (volume->unix_mount)
    {
        id = volume->unix_mount;
        id_len = strlen( volume->unix_mount ) + 1;
    }
    if (volume->mount) set_mount_point_id( volume->mount, id, id_len );
    if (drive && drive->mount) set_mount_point_id( drive->mount, id, id_len );

    return STATUS_SUCCESS;
}

/* change the drive letter or volume for an existing drive */
static void set_drive_info( struct dos_drive *drive, int letter, struct volume *volume )
{
    if (drive->drive != letter)
    {
        if (drive->mount) delete_mount_point( drive->mount );
        drive->mount = NULL;
        drive->drive = letter;
    }
    if (drive->volume != volume)
    {
        if (drive->mount) delete_mount_point( drive->mount );
        drive->mount = NULL;
        grab_volume( volume );
        release_volume( drive->volume );
        drive->volume = volume;
    }
}

/* create devices for mapped drives */
static void create_drive_devices(void)
{
    char dosdev[] = "a::";
    struct dos_drive *drive;
    struct volume *volume;
    unsigned int i;
    HKEY drives_key;
    enum device_type drive_type;
    WCHAR driveW[] = L"a:";

    if (RegOpenKeyW( HKEY_LOCAL_MACHINE, L"Software\\Wine\\Drives", &drives_key )) drives_key = 0;

    for (i = 0; i < MAX_DOS_DRIVES; i++)
    {
        char link[4096], unix_dev[4096];
        char *unix_device = NULL;
        struct get_dosdev_symlink_params params = { dosdev, link, sizeof(link) };

        dosdev[0] = 'a' + i;
        dosdev[2] = 0;
        if (MOUNTMGR_CALL( get_dosdev_symlink, &params )) continue;
        dosdev[2] = ':';
        params.dest = unix_dev;
        params.size = sizeof(unix_dev);
        if (!MOUNTMGR_CALL( get_dosdev_symlink, &params )) unix_device = unix_dev;

        drive_type = i < 2 ? DEVICE_FLOPPY : DEVICE_HARDDISK_VOL;
        if (drives_key)
        {
            WCHAR buffer[32];
            DWORD j, type, size = sizeof(buffer);

            driveW[0] = 'a' + i;
            if (!RegQueryValueExW( drives_key, driveW, NULL, &type, (BYTE *)buffer, &size ) &&
                type == REG_SZ)
            {
                for (j = 0; j < ARRAY_SIZE(drive_types); j++)
                    if (drive_types[j][0] && !wcsicmp( buffer, drive_types[j] ))
                    {
                        drive_type = j;
                        break;
                    }
                if (drive_type == DEVICE_FLOPPY && i >= 2) drive_type = DEVICE_HARDDISK;
            }
        }

        volume = find_matching_volume( NULL, unix_device, link, drive_type );
        if (!create_dos_device( volume, NULL, i, drive_type, &drive ))
        {
            /* don't reset uuid if we used an existing volume */
            const GUID *guid = volume ? NULL : get_default_uuid(i);
            set_volume_info( drive->volume, drive, unix_device, link, drive_type, guid, NULL, NULL );
        }
        if (volume) release_volume( volume );
    }
    RegCloseKey( drives_key );
}

/* fill in the "Logical Unit" key for a given SCSI address */
static void create_scsi_entry( struct volume *volume, const struct scsi_info *info )
{
    static UCHAR tape_no = 0;

    WCHAR dataW[50];
    DWORD sizeW;
    DWORD value;
    const char *data;
    HKEY scsi_key;
    HKEY port_key;
    HKEY bus_key;
    HKEY target_key;
    HKEY lun_key;

    if (RegOpenKeyExW( HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\Scsi", 0, KEY_READ|KEY_WRITE, &scsi_key )) return;

    swprintf( dataW, ARRAY_SIZE( dataW ), L"Scsi Port %d", info->addr.PortNumber );
    if (RegCreateKeyExW( scsi_key, dataW, 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &port_key, NULL )) return;
    RegCloseKey( scsi_key );

    RtlMultiByteToUnicodeN( dataW, sizeof(dataW), &sizeW, info->driver, strlen(info->driver)+1);
    RegSetValueExW( port_key, L"Driver", 0, REG_SZ, (const BYTE *)dataW, sizeW );
    value = 10;
    RegSetValueExW( port_key, L"FirstBusTimeScanInMs", 0, REG_DWORD, (const BYTE *)&value, sizeof(value));

    value = 0;

    swprintf( dataW, ARRAY_SIZE( dataW ), L"Scsi Bus %d", info->addr.PathId );
    if (RegCreateKeyExW( port_key, dataW, 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &bus_key, NULL )) return;
    RegCloseKey( port_key );

    swprintf( dataW, ARRAY_SIZE( dataW ), L"Initiator Id %d", info->init_id );
    if (RegCreateKeyExW( bus_key, dataW, 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &target_key, NULL )) return;
    RegCloseKey( target_key );

    swprintf( dataW, ARRAY_SIZE( dataW ), L"Target Id %d", info->addr.TargetId );
    if (RegCreateKeyExW( bus_key, dataW, 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &target_key, NULL )) return;
    RegCloseKey( bus_key );

    swprintf( dataW, ARRAY_SIZE( dataW ), L"Logical Unit Id %d", info->addr.Lun );
    if (RegCreateKeyExW( target_key, dataW, 0, NULL, REG_OPTION_VOLATILE, KEY_ALL_ACCESS, NULL, &lun_key, NULL )) return;
    RegCloseKey( target_key );

    switch (info->type)
    {
    case SCSI_DISK_PERIPHERAL:              data = "DiskPeripheral"; break;
    case SCSI_TAPE_PERIPHERAL:              data = "TapePeripheral"; break;
    case SCSI_PRINTER_PERIPHERAL:           data = "PrinterPeripheral"; break;
    case SCSI_WORM_PERIPHERAL:              data = "WormPeripheral"; break;
    case SCSI_CDROM_PERIPHERAL:             data = "CdRomPeripheral"; break;
    case SCSI_SCANNER_PERIPHERAL:           data = "ScannerPeripheral"; break;
    case SCSI_OPTICAL_DISK_PERIPHERAL:      data = "OpticalDiskPeripheral"; break;
    case SCSI_MEDIUM_CHANGER_PERIPHERAL:    data = "MediumChangerPeripheral"; break;
    case SCSI_COMMS_PERIPHERAL:             data = "CommunicationsPeripheral"; break;
    case SCSI_ASC_GRAPHICS_PERIPHERAL:
    case SCSI_ASC_GRAPHICS2_PERIPHERAL:     data = "ASCPrePressGraphicsPeripheral"; break;
    case SCSI_ARRAY_PERIPHERAL:             data = "ArrayPeripheral"; break;
    case SCSI_ENCLOSURE_PERIPHERAL:         data = "EnclosurePeripheral"; break;
    case SCSI_REDUCED_DISK_PERIPHERAL:      data = "RBCPeripheral"; break;
    case SCSI_CARD_READER_PERIPHERAL:       data = "CardReaderPeripheral"; break;
    case SCSI_BRIDGE_PERIPHERAL:            data = "BridgePeripheral"; break;
    case SCSI_OBJECT_STORAGE_PERIPHERAL:    /* Object-based storage devices */
    case SCSI_DRIVE_CONTROLLER_PERIPHERAL:  /* Automation/drive controllers */
    case SCSI_REDUCED_CDROM_PERIPHERAL:     /* Reduced-commands MM devices */
    case SCSI_PROCESSOR_PERIPHERAL:         /* Processor devices (considered to be "Other" by Windows) */
    default:                                data = "OtherPeripheral"; break;
    }
    RtlMultiByteToUnicodeN( dataW, sizeof(dataW), &sizeW, data, strlen(data)+1);
    RegSetValueExW( lun_key, L"Type", 0, REG_SZ, (const BYTE *)dataW, sizeW );

    RtlMultiByteToUnicodeN( dataW, sizeof(dataW), &sizeW, info->model, strlen(info->model)+1);
    RegSetValueExW( lun_key, L"Identifier", 0, REG_SZ, (const BYTE *)dataW, sizeW );

    if (volume)
    {
        UNICODE_STRING *dev = &volume->device->name;
        WCHAR *buffer = wcschr( dev->Buffer+1, '\\' ) + 1;
        ULONG length = dev->Length - (buffer - dev->Buffer)*sizeof(WCHAR);
        RegSetValueExW( lun_key, L"DeviceName", 0, REG_SZ, (const BYTE *)buffer, length );
    }
    else if (info->type == SCSI_TAPE_PERIPHERAL)
    {
        swprintf( dataW, ARRAY_SIZE( dataW ), L"Tape%d", tape_no++ );
        RegSetValueExW( lun_key, L"DeviceName", 0, REG_SZ, (const BYTE *)dataW, lstrlenW( dataW ) );
    }

    RegCloseKey( lun_key );
}

/* create a new disk volume */
NTSTATUS add_volume( const char *udi, const char *unix_device, const char *mount_point,
                     enum device_type type, const GUID *guid, const char *disk_serial,
                     const char *label, const struct scsi_info *scsi_info )
{
    struct volume *volume;
    NTSTATUS status = STATUS_SUCCESS;

    TRACE( "adding %s device %s mount %s type %u uuid %s\n", debugstr_a(udi),
           debugstr_a(unix_device), debugstr_a(mount_point), type, debugstr_guid(guid) );

    EnterCriticalSection( &device_section );
    LIST_FOR_EACH_ENTRY( volume, &volumes_list, struct volume, entry )
        if (volume->udi && !strcmp( udi, volume->udi ))
        {
            grab_volume( volume );
            goto found;
        }

    /* udi not found, search for a non-dynamic volume */
    if ((volume = find_matching_volume( udi, unix_device, mount_point, type ))) set_volume_udi( volume, udi );
    else status = create_volume( udi, type, &volume );

found:
    if (!status) status = set_volume_info( volume, NULL, unix_device, mount_point, type, guid, label, disk_serial );
    if (!status && scsi_info) create_scsi_entry( volume, scsi_info );
    if (volume) release_volume( volume );
    LeaveCriticalSection( &device_section );
    return status;
}

/* remove a disk volume */
static BOOL volume_device_node_exists( struct volume *volume );

NTSTATUS remove_volume( const char *udi )
{
    NTSTATUS status = STATUS_NO_SUCH_DEVICE;
    struct volume *volume;

    EnterCriticalSection( &device_section );
    LIST_FOR_EACH_ENTRY( volume, &volumes_list, struct volume, entry )
    {
        if (!volume->udi || strcmp( udi, volume->udi )) continue;
        if (volume_device_node_exists( volume ))
        {
            TRACE( "keeping volume for %s: device node still exists\n",
                   volume->device->unix_device );
            status = STATUS_SUCCESS;
            break;
        }
        set_volume_udi( volume, NULL );
        status = STATUS_SUCCESS;
        break;
    }
    LeaveCriticalSection( &device_section );
    return status;
}


/* create a new dos drive */
NTSTATUS add_dos_device( int letter, const char *udi, const char *unix_device,
                         const char *mount_point, enum device_type type, const GUID *guid,
                         const char *label, const struct scsi_info *scsi_info )
{
    HKEY hkey;
    NTSTATUS status = STATUS_SUCCESS;
    struct dos_drive *drive, *next;
    struct volume *volume;
    int notify = -1;
    char dosdev[] = "a::";

    EnterCriticalSection( &device_section );
    volume = find_matching_volume( udi, unix_device, mount_point, type );

    if (letter == -1)  /* auto-assign a letter */
    {
        struct add_drive_params params = { unix_device, type, &letter };
        if ((status = MOUNTMGR_CALL( add_drive, &params ))) goto done;

        LIST_FOR_EACH_ENTRY_SAFE( drive, next, &drives_list, struct dos_drive, entry )
        {
            if (drive->volume->udi && !strcmp( udi, drive->volume->udi )) goto found;
            if (drive->drive == letter) delete_dos_device( drive );
        }
    }
    else  /* simply reset the device symlink */
    {
        struct set_dosdev_symlink_params params = { dosdev, unix_device };

        LIST_FOR_EACH_ENTRY( drive, &drives_list, struct dos_drive, entry )
            if (drive->drive == letter) break;

        dosdev[0] = 'a' + letter;
        if (&drive->entry == &drives_list)
        {
            MOUNTMGR_CALL( set_dosdev_symlink, &params );
        }
        else
        {
            if (!unix_device || !drive->volume->device->unix_device ||
                strcmp( unix_device, drive->volume->device->unix_device ))
                MOUNTMGR_CALL( set_dosdev_symlink, &params );
            delete_dos_device( drive );
        }
    }

    if ((status = create_dos_device( volume, udi, letter, type, &drive ))) goto done;

found:
    if (!guid && !volume) guid = get_default_uuid( letter );
    if (!volume) volume = grab_volume( drive->volume );
    set_drive_info( drive, letter, volume );
    dosdev[0] = 'a' + drive->drive;
    dosdev[2] = 0;
    if (!mount_point || !volume->unix_mount || strcmp( mount_point, volume->unix_mount ))
    {
        struct set_dosdev_symlink_params params = { dosdev, mount_point };
        MOUNTMGR_CALL( set_dosdev_symlink, &params );
    }
    set_volume_info( volume, drive, unix_device, mount_point, type, guid, label, NULL );

    TRACE( "added device %c: udi %s for %s on %s type %u\n",
           'a' + drive->drive, debugstr_a(udi), debugstr_a(unix_device),
           debugstr_a(mount_point), type );

    /* hack: force the drive type in the registry */
    if (!RegCreateKeyW( HKEY_LOCAL_MACHINE, L"Software\\Wine\\Drives", &hkey ))
    {
        const WCHAR *type_name = drive_types[type];
        WCHAR name[] = L"a:";

        name[0] += drive->drive;
        if (!type_name[0] && type == DEVICE_HARDDISK) type_name = drive_types[DEVICE_FLOPPY];
        if (type_name[0])
            RegSetValueExW( hkey, name, 0, REG_SZ, (const BYTE *)type_name,
                            (lstrlenW(type_name) + 1) * sizeof(WCHAR) );
        else
            RegDeleteValueW( hkey, name );
        RegCloseKey( hkey );
    }

    if (udi) notify = drive->drive;
    if (scsi_info) create_scsi_entry( volume, scsi_info );

done:
    if (volume) release_volume( volume );
    LeaveCriticalSection( &device_section );
    if (notify != -1) send_notify( notify, DBT_DEVICEARRIVAL );
    return status;
}

/* Does the volume's unix device node still exist? Udisks emits
 * remove+add pairs for the same device on partition-table
 * changes (e.g. after CREATE_DISK/SET_DRIVE_LAYOUT writes);
 * deleting the volume on the remove half loses its GUID mount
 * point just as callers are polling for it. Caller holds
 * device_section. */
static BOOL volume_device_node_exists( struct volume *volume )
{
    struct get_mount_point_params params;
    NTSTATUS status;

    if (!volume->device || !volume->device->unix_device) return FALSE;
    memset( &params, 0, sizeof(params) );
    params.unix_device = volume->device->unix_device;
    status = MOUNTMGR_CALL( get_mount_point, &params );
    return status != STATUS_NO_SUCH_DEVICE;
}

/* remove an existing dos drive, by letter or udi */
NTSTATUS remove_dos_device( int letter, const char *udi )
{
    NTSTATUS status = STATUS_NO_SUCH_DEVICE;
    HKEY hkey;
    struct dos_drive *drive;
    char dosdev[] = "a:";
    int notify = -1;

    EnterCriticalSection( &device_section );
    LIST_FOR_EACH_ENTRY( drive, &drives_list, struct dos_drive, entry )
    {
        struct set_dosdev_symlink_params params = { dosdev, NULL };

        if (udi)
        {
            if (!drive->volume->udi) continue;
            if (strcmp( udi, drive->volume->udi )) continue;
            if (volume_device_node_exists( drive->volume ))
            {
                TRACE( "keeping volume for %s: device node still exists\n",
                       drive->volume->device->unix_device );
                status = STATUS_SUCCESS;
                break;
            }
            set_volume_udi( drive->volume, NULL );
        }
        else if (drive->drive != letter) continue;

        dosdev[0] = 'a' + drive->drive;
        MOUNTMGR_CALL( set_dosdev_symlink, &params );

        /* clear the registry key too */
        if (!RegOpenKeyW( HKEY_LOCAL_MACHINE, L"Software\\Wine\\Drives", &hkey ))
        {
            WCHAR name[] = L"a:";
            name[0] += drive->drive;
            RegDeleteValueW( hkey, name );
            RegCloseKey( hkey );
        }

        if (udi && drive->volume->unix_mount) notify = drive->drive;

        delete_dos_device( drive );
        status = STATUS_SUCCESS;
        break;
    }
    LeaveCriticalSection( &device_section );
    if (notify != -1) send_notify( notify, DBT_DEVICEREMOVECOMPLETE );
    return status;
}

static enum mountmgr_fs_type get_mountmgr_fs_type(enum fs_type fs_type)
{
    switch (fs_type)
    {
    case FS_ISO9660: return MOUNTMGR_FS_TYPE_ISO9660;
    case FS_UDF:     return MOUNTMGR_FS_TYPE_UDF;
    case FS_FAT1216: return MOUNTMGR_FS_TYPE_FAT;
    case FS_FAT32:   return MOUNTMGR_FS_TYPE_FAT32;
    default:         return MOUNTMGR_FS_TYPE_NTFS;
    }
}

/* query information about an existing dos drive, by letter or udi */
static struct volume *find_volume_by_letter( int letter )
{
    struct volume *volume = NULL;
    struct dos_drive *drive;

    LIST_FOR_EACH_ENTRY( drive, &drives_list, struct dos_drive, entry )
    {
        if (drive->drive != letter) continue;
        volume = grab_volume( drive->volume );
        TRACE( "found matching volume %s for drive letter %c:\n", debugstr_guid(&volume->guid),
               'a' + letter );
        break;
    }
    return volume;
}

/* query information about an existing unix device, by dev_t */
static struct volume *find_volume_by_unixdev( ULONGLONG unix_dev )
{
    struct volume *volume;

    LIST_FOR_EACH_ENTRY( volume, &volumes_list, struct volume, entry )
    {
        struct match_unixdev_params params = { volume->device->unix_device, unix_dev };
        if (!volume->device->unix_device || !MOUNTMGR_CALL( match_unixdev, &params ))
            continue;

        TRACE( "found matching volume %s\n", debugstr_guid(&volume->guid) );
        return grab_volume( volume );
    }
    return NULL;
}

/* implementation of IOCTL_MOUNTMGR_QUERY_UNIX_DRIVE */
/* Refresh a volume's unix_mount from the host mount table, so
 * mounts made after the last udisks event (desktop automount,
 * fmifs, manual mounts in another namespace) are reflected.
 * Caller must hold device_section. Also keeps the dosdevices
 * filesystem symlink for the volume's letter in sync. */
static void refresh_volume_mount( struct volume *volume )
{
    struct get_mount_point_params params;
    struct dos_drive *drive;

    if (!volume || !volume->device || !volume->device->unix_device) return;
    memset( &params, 0, sizeof(params) );
    params.unix_device = volume->device->unix_device;
    if (MOUNTMGR_CALL( get_mount_point, &params )) return;
    if (!params.mount_point[0]) return;
    if (volume->unix_mount && !strcmp( volume->unix_mount, params.mount_point )) return;

    TRACE( "volume mount %s -> %s\n",
           volume->unix_mount ? volume->unix_mount : "(null)", params.mount_point );
    free( volume->unix_mount );
    volume->unix_mount = strdup( params.mount_point );
    /* Mount point changed (e.g. freshly formatted filesystem):
     * re-read cached label/serial for the new mount. */
    get_filesystem_label( volume );
    get_filesystem_serial( volume );

    LIST_FOR_EACH_ENTRY( drive, &drives_list, struct dos_drive, entry )
    {
        if (drive->volume == volume)
        {
            char dosdev[4];
            struct set_dosdev_symlink_params symparams;

            dosdev[0] = 'a' + drive->drive;
            dosdev[1] = ':';
            dosdev[2] = 0;
            symparams.dev = dosdev;
            symparams.dest = params.mount_point;
            MOUNTMGR_CALL( set_dosdev_symlink, &symparams );
            break;
        }
    }
}

/* Find a volume by a name containing Volume{guid}. Caller must
 * hold device_section; returns a grabbed reference or NULL. */
static struct volume *find_volume_by_guid_name( const WCHAR *name )
{
    struct volume *vol;
    const WCHAR *guid_part = wcsstr( name, L"Volume{" );
    const WCHAR *end;
    WCHAR segment[64];
    size_t len;

    if (!guid_part) return NULL;
    end = wcschr( guid_part, '}' );
    if (!end) return NULL;
    len = (size_t)(end - guid_part) + 1;
    if (len >= ARRAY_SIZE(segment)) return NULL;
    memcpy( segment, guid_part, len * sizeof(WCHAR) );
    segment[len] = 0;

    LIST_FOR_EACH_ENTRY( vol, &volumes_list, struct volume, entry )
    {
        WCHAR volname[64];

        swprintf( volname, ARRAY_SIZE(volname),
                  L"Volume{%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X}",
                  (unsigned int)vol->guid.Data1, vol->guid.Data2, vol->guid.Data3,
                  vol->guid.Data4[0], vol->guid.Data4[1], vol->guid.Data4[2], vol->guid.Data4[3],
                  vol->guid.Data4[4], vol->guid.Data4[5], vol->guid.Data4[6], vol->guid.Data4[7] );
        if (!lstrcmpiW( segment, volname )) return grab_volume( vol );
    }
    return NULL;
}

/* Resolve a volume name containing Volume{guid} to the volume's
 * current unix mount point (after refreshing it from the host
 * mount table). Fork-private ioctl handler helper. */
NTSTATUS query_unix_path_for_volume_name( const WCHAR *name, WCHAR *out, ULONG outsize,
                                          ULONG *written )
{
    struct volume *vol;
    NTSTATUS status = STATUS_NOT_FOUND;

    *written = 0;
    EnterCriticalSection( &device_section );
    vol = find_volume_by_guid_name( name );
    if (vol)
    {
        refresh_volume_mount( vol );
        if (vol->unix_mount)
        {
            ULONG wr = 0;

            if ((strlen( vol->unix_mount ) + 1) * sizeof(WCHAR) > outsize)
                status = STATUS_BUFFER_TOO_SMALL;
            else
            {
                RtlMultiByteToUnicodeN( out, outsize, &wr, vol->unix_mount,
                                        (ULONG)strlen( vol->unix_mount ) + 1 );
                *written = wr;
                status = STATUS_SUCCESS;
            }
        }
        release_volume( vol );
    }
    LeaveCriticalSection( &device_section );
    return status;
}

/* Mount an existing GUID volume at a drive letter, mirroring
 * add_dos_device's tail but reusing the volume (no duplicate
 * device creation). Fork-private ioctl handler helper. */
NTSTATUS mount_guid_volume_at_letter( const WCHAR *name, WCHAR letter_ch )
{
    struct volume *volume;
    struct dos_drive *drive;
    NTSTATUS status = STATUS_NOT_FOUND;
    int letter = towlower( letter_ch ) - 'a';
    char *udev = NULL, *mnt = NULL, *serial = NULL;

    if (!name || letter < 0 || letter >= 26) return STATUS_INVALID_PARAMETER;

    EnterCriticalSection( &device_section );
    volume = find_volume_by_guid_name( name );
    if (!volume) goto done;

    refresh_volume_mount( volume );
    /* A partition freshly formatted by a Windows app may not be mounted
     * by the host yet. Mount it on demand so the drive letter can serve
     * file I/O, then continue with the mount point. */
    if (!volume->unix_mount || !strncmp( volume->unix_mount, "/dev/", 5 ))
    {
        struct mount_volume_params params = {0};

        params.unix_device = volume->device->unix_device;
        if (!MOUNTMGR_CALL( mount_volume, &params ) && params.mount_point[0])
        {
            free( volume->unix_mount );
            volume->unix_mount = strdup( params.mount_point );
        }
    }
    /* Only mount when the volume currently resolves to a mounted
     * directory; a raw block device path cannot serve file I/O. */
    if (!volume->unix_mount || !strncmp( volume->unix_mount, "/dev/", 5 )) goto done;

    /* Remove any existing drive at this letter bound to another volume. */
    LIST_FOR_EACH_ENTRY( drive, &drives_list, struct dos_drive, entry )
    {
        if (drive->drive == letter && drive->volume != volume)
        {
            delete_dos_device( drive );
            break;
        }
    }

    drive = NULL;
    LIST_FOR_EACH_ENTRY( drive, &drives_list, struct dos_drive, entry )
    {
        if (drive->drive == letter) break;
    }
    if (&drive->entry != &drives_list)
    {
        if (drive->volume != volume) goto done; /* unreachable safety */
    }
    else if ((status = create_dos_device( volume, NULL, letter,
                                          volume->device->type, &drive )))
        goto done;

    {
        char dosdev[4];
        struct set_dosdev_symlink_params symparams;

        dosdev[0] = 'a' + letter;
        dosdev[1] = ':';
        dosdev[2] = 0;
        symparams.dev = dosdev;
        symparams.dest = volume->unix_mount;
        MOUNTMGR_CALL( set_dosdev_symlink, &symparams );
    }

    /* set_volume_info frees and re-strdups the device strings, so
     * pass copies rather than the device-owned pointers. */
    udev = volume->device->unix_device ? strdup( volume->device->unix_device ) : NULL;
    serial = volume->device->disk_serial ? strdup( volume->device->disk_serial ) : NULL;
    mnt = strdup( volume->unix_mount );
    status = set_volume_info( volume, drive, udev, mnt, volume->device->type,
                              &volume->guid, NULL, serial );
    free( udev );
    free( serial );
    free( mnt );

done:
    if (volume) release_volume( volume );
    LeaveCriticalSection( &device_section );
    return status;
}

NTSTATUS query_unix_drive( void *buff, SIZE_T insize, SIZE_T outsize, IO_STATUS_BLOCK *iosb )
{
    const struct mountmgr_unix_drive *input = buff;
    struct mountmgr_unix_drive *output = NULL;
    char *unix_device, *mount_point;
    int letter = towlower( input->letter );
    DWORD size, type = DEVICE_UNKNOWN, serial;
    NTSTATUS status = STATUS_SUCCESS;
    enum mountmgr_fs_type fs_type;
    enum device_type device_type;
    struct volume *volume;
    char *ptr;
    WCHAR *label;

    if (letter && (letter < 'a' || letter > 'z')) return STATUS_INVALID_PARAMETER;

    EnterCriticalSection( &device_section );
    if (letter)
        volume = find_volume_by_letter( letter - 'a' );
    else
        volume = find_volume_by_unixdev( input->unix_dev );
    if (volume)
    {
        refresh_volume_mount( volume );
        device_type = volume->device->type;
        fs_type = get_mountmgr_fs_type( volume->fs_type );
        serial = volume->serial;
        unix_device = strdup( volume->device->unix_device );
        mount_point = strdup( volume->unix_mount );
        label = wcsdup( volume->label );
        release_volume( volume );
    }
    LeaveCriticalSection( &device_section );

    if (!volume)
        return STATUS_NO_SUCH_DEVICE;

    switch (device_type)
    {
    case DEVICE_UNKNOWN:      type = DRIVE_UNKNOWN; break;
    case DEVICE_HARDDISK:     type = DRIVE_REMOVABLE; break;
    case DEVICE_HARDDISK_VOL: type = DRIVE_FIXED; break;
    case DEVICE_FLOPPY:       type = DRIVE_REMOVABLE; break;
    case DEVICE_CDROM:        type = DRIVE_CDROM; break;
    case DEVICE_DVD:          type = DRIVE_CDROM; break;
    case DEVICE_NETWORK:      type = DRIVE_REMOTE; break;
    case DEVICE_RAMDISK:      type = DRIVE_RAMDISK; break;
    }

    size = sizeof(*output);
    if (label) size += (lstrlenW(label) + 1) * sizeof(WCHAR);
    if (unix_device) size += strlen( unix_device ) + 1;
    if (mount_point) size += strlen(mount_point) + 1;

    input = NULL;
    output = buff;
    output->size = size;
    output->letter = letter;
    output->type = type;
    output->fs_type = fs_type;
    output->serial = serial;
    output->mount_point_offset = 0;
    output->device_offset = 0;
    output->label_offset = 0;

    ptr = (char *)(output + 1);

    if (label && ptr + (lstrlenW(label) + 1) * sizeof(WCHAR) - (char *)output <= outsize)
    {
        output->label_offset = ptr - (char *)output;
        lstrcpyW( (WCHAR *)ptr, label );
        ptr += (lstrlenW(label) + 1) * sizeof(WCHAR);
    }
    if (mount_point && ptr + strlen(mount_point) + 1 - (char *)output <= outsize)
    {
        output->mount_point_offset = ptr - (char *)output;
        strcpy( ptr, mount_point );
        ptr += strlen(ptr) + 1;
    }
    if (unix_device && ptr + strlen( unix_device ) + 1 - (char *)output <= outsize)
    {
        output->device_offset = ptr - (char *)output;
        strcpy( ptr, unix_device );
        ptr += strlen(ptr) + 1;
    }

    TRACE( "returning %c: dev %s mount %s type %lu\n",
           letter, debugstr_a(unix_device), debugstr_a(mount_point), type );

    iosb->Information = ptr - (char *)output;
    if (size > outsize) status = STATUS_BUFFER_OVERFLOW;

    free( unix_device );
    free( mount_point );
    free( label );
    return status;
}

static char *get_whole_disk_unix_device( struct disk_device *dev );

static NTSTATUS query_property( struct disk_device *device, IRP *irp )
{
    IO_STACK_LOCATION *irpsp = IoGetCurrentIrpStackLocation( irp );
    STORAGE_PROPERTY_QUERY *query = irp->AssociatedIrp.SystemBuffer;
    NTSTATUS status;

    if (!irp->AssociatedIrp.SystemBuffer
        || irpsp->Parameters.DeviceIoControl.InputBufferLength < sizeof(STORAGE_PROPERTY_QUERY))
    {
        return STATUS_INVALID_PARAMETER;
    }

    /* Try to persuade application not to check property */
    if (query->QueryType == PropertyExistsQuery)
    {
        return STATUS_NOT_SUPPORTED;
    }

    switch (query->PropertyId)
    {
    case StorageDeviceProperty:
    {
        STORAGE_DEVICE_DESCRIPTOR *descriptor;
        STORAGE_BUS_TYPE bus_type = BusTypeScsi;
        BOOL removable = FALSE;
        char vendor[64] = "", product[64] = "";
        unsigned short usb_vid = 0, usb_pid = 0;
        const char *serial_str = device->disk_serial;
        char *unixdev = get_whole_disk_unix_device( device );
        DWORD len = sizeof(*descriptor);

        if (unixdev)
        {
            struct disk_read_params params;

            memset( &params, 0, sizeof(params) );
            params.unix_device = unixdev;
            params.removable = (unsigned int)-1;
            if (!MOUNTMGR_CALL( disk_read, &params ))
            {
                if (!strcmp( params.transport, "usb" )) bus_type = BusTypeUsb;
                else if (!strcmp( params.transport, "sata" )) bus_type = BusTypeSata;
                else if (!strncmp( unixdev, "/dev/nvme", 9 )) bus_type = BusTypeNvme;
                else if (!strncmp( unixdev, "/dev/mmcblk", 11 )) bus_type = BusTypeMmc;
                if (params.removable != (unsigned int)-1) removable = params.removable;
                else if (bus_type == BusTypeUsb) removable = TRUE;
                strcpy( vendor, params.usb_vendor );
                strcpy( product, params.usb_product );
                usb_vid = params.usb_vid;
                usb_pid = params.usb_pid;
            }
            /* Partition devices created from dosdevices scans may
             * have no disk serial of their own; report the whole
             * disk's serial so every PhysicalDriveN handle for the
             * same physical disk identifies identically. */
            if (!serial_str || !serial_str[0])
            {
                struct volume *vol;

                LIST_FOR_EACH_ENTRY( vol, &volumes_list, struct volume, entry )
                {
                    struct disk_device *d = vol->device;

                    if (d && d->unix_device && !strcmp( d->unix_device, unixdev ) &&
                        d->disk_serial && d->disk_serial[0])
                    {
                        serial_str = d->disk_serial;
                        break;
                    }
                }
            }
            free( unixdev );
        }
        TRACE( "storage descriptor: bus %d removable %d vendor %s product %s vid %04x pid %04x\n",
               bus_type, removable, vendor, product, usb_vid, usb_pid );
        if (vendor[0]) len += strlen( vendor ) + 1;
        if (product[0]) len += strlen( product ) + 1;
        if (serial_str && serial_str[0]) len += strlen( serial_str ) + 1;

        if (irpsp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(STORAGE_DESCRIPTOR_HEADER))
            status = STATUS_INVALID_PARAMETER;
        else if (irpsp->Parameters.DeviceIoControl.OutputBufferLength < len)
        {
            descriptor = irp->AssociatedIrp.SystemBuffer;
            descriptor->Version = sizeof(STORAGE_DEVICE_DESCRIPTOR);
            descriptor->Size = len;
            irp->IoStatus.Information = sizeof(STORAGE_DESCRIPTOR_HEADER);
            status = STATUS_SUCCESS;
        }
        else
        {
            DWORD offset = sizeof(*descriptor);

            memset( irp->AssociatedIrp.SystemBuffer, 0, irpsp->Parameters.DeviceIoControl.OutputBufferLength );
            descriptor = irp->AssociatedIrp.SystemBuffer;
            descriptor->Version = sizeof(STORAGE_DEVICE_DESCRIPTOR);
            descriptor->Size = len;
            descriptor->DeviceType = FILE_DEVICE_DISK;
            descriptor->DeviceTypeModifier = 0;
            descriptor->RemovableMedia = removable;
            descriptor->CommandQueueing = FALSE;
            descriptor->ProductRevisionOffset = 0;
            descriptor->BusType = bus_type;
            descriptor->RawPropertiesLength = 0;
            if (vendor[0])
            {
                descriptor->VendorIdOffset = offset;
                strcpy( (char *)descriptor + offset, vendor );
                offset += strlen( vendor ) + 1;
            }
            else descriptor->VendorIdOffset = 0;
            if (product[0])
            {
                descriptor->ProductIdOffset = offset;
                strcpy( (char *)descriptor + offset, product );
                offset += strlen( product ) + 1;
            }
            else descriptor->ProductIdOffset = 0;
            if (!serial_str || !serial_str[0]) descriptor->SerialNumberOffset = 0;
            else
            {
                descriptor->SerialNumberOffset = offset;
                strcpy( (char *)descriptor + offset, serial_str );
            }
            /* Private channel to our setupapi synthesis: pack the real
             * USB VID/PID into the descriptor tail padding (unused when
             * RawPropertiesLength is 0) so instance IDs can carry the
             * actual IDs instead of placeholders. */
            if (usb_vid || usb_pid)
                *(ULONG *)((BYTE *)descriptor + offsetof( STORAGE_DEVICE_DESCRIPTOR, RawDeviceProperties )) =
                    usb_vid | ((ULONG)usb_pid << 16);
            irp->IoStatus.Information = len;
            status = STATUS_SUCCESS;
        }

        break;
    }
    case StorageDeviceSeekPenaltyProperty:
    {
        DEVICE_SEEK_PENALTY_DESCRIPTOR *d = irp->AssociatedIrp.SystemBuffer;

        if (irpsp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(STORAGE_DESCRIPTOR_HEADER))
        {
            status = STATUS_INVALID_PARAMETER;
        }
        else
        {
            if (irpsp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(*d))
            {
                d->Version = d->Size = sizeof(*d);
                irp->IoStatus.Information = sizeof(STORAGE_DESCRIPTOR_HEADER);
            }
            else
            {
                FIXME( "Faking StorageDeviceSeekPenaltyProperty data.\n" );

                memset( d, 0, sizeof(*d) );
                d->Version = d->Size = sizeof(*d);
                irp->IoStatus.Information = sizeof(*d);
            }
            status = STATUS_SUCCESS;
        }
        break;
    }
    case StorageDeviceTrimProperty:
    {
        DEVICE_TRIM_DESCRIPTOR *d = irp->AssociatedIrp.SystemBuffer;

        if (irpsp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(STORAGE_DESCRIPTOR_HEADER))
            status = STATUS_INVALID_PARAMETER;
        else
        {
            if (irpsp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(*d))
            {
                d->Version = d->Size = sizeof(*d);
                irp->IoStatus.Information = sizeof(STORAGE_DESCRIPTOR_HEADER);
            }
            else
            {
                FIXME( "Returning TRUE for StorageDeviceTrimProperty.\n" );
                d->Version = d->Size = sizeof(*d);
                d->TrimEnabled = TRUE;
                irp->IoStatus.Information = sizeof(*d);
            }
            status = STATUS_SUCCESS;
        }
        break;
    }

    default:
        FIXME( "Unsupported property %#x\n", query->PropertyId );
        status = STATUS_NOT_SUPPORTED;
        break;
    }
    return status;
}

static NTSTATUS WINAPI disk_query_volume( DEVICE_OBJECT *device, IRP *irp )
{
    IO_STACK_LOCATION *irpsp = IoGetCurrentIrpStackLocation( irp );
    int info_class = irpsp->Parameters.QueryVolume.FsInformationClass;
    ULONG length = irpsp->Parameters.QueryVolume.Length;
    struct disk_device *dev = device->DeviceExtension;
    PIO_STATUS_BLOCK io = &irp->IoStatus;
    struct volume *volume;
    NTSTATUS status;

    TRACE( "volume query %x length %lu\n", info_class, length );

    EnterCriticalSection( &device_section );
    volume = dev->volume;
    if (!volume)
    {
        status = STATUS_BAD_DEVICE_TYPE;
        goto done;
    }
    refresh_volume_mount( volume );

    switch(info_class)
    {
    case FileFsVolumeInformation:
    {

        FILE_FS_VOLUME_INFORMATION *info = irp->AssociatedIrp.SystemBuffer;

        if (length < sizeof(FILE_FS_VOLUME_INFORMATION))
        {
            status = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }

        info->VolumeCreationTime.QuadPart = 0; /* FIXME */
        info->VolumeSerialNumber = volume->serial;
        info->VolumeLabelLength = min( lstrlenW(volume->label) * sizeof(WCHAR),
                                       length - offsetof( FILE_FS_VOLUME_INFORMATION, VolumeLabel ) );
        info->SupportsObjects = (get_mountmgr_fs_type(volume->fs_type) == MOUNTMGR_FS_TYPE_NTFS);
        memcpy( info->VolumeLabel, volume->label, info->VolumeLabelLength );

        io->Information = offsetof( FILE_FS_VOLUME_INFORMATION, VolumeLabel ) + info->VolumeLabelLength;
        status = STATUS_SUCCESS;
        break;
    }
    case FileFsSizeInformation:
    {
        FILE_FS_SIZE_INFORMATION *info = irp->AssociatedIrp.SystemBuffer;
        struct size_info size_info = { 0, 0, 0, 0, 0 };
        struct get_volume_size_info_params params = { volume->unix_mount, &size_info };

        if (length < sizeof(FILE_FS_SIZE_INFORMATION))
        {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        if ((status = MOUNTMGR_CALL( get_volume_size_info, &params )) == STATUS_SUCCESS)
        {
            info->TotalAllocationUnits.QuadPart = size_info.total_allocation_units;
            info->AvailableAllocationUnits.QuadPart = size_info.caller_available_allocation_units;
            info->SectorsPerAllocationUnit = size_info.sectors_per_allocation_unit;
            info->BytesPerSector = size_info.bytes_per_sector;
            io->Information = sizeof(*info);
            status = STATUS_SUCCESS;
        }

        break;
    }
    case FileFsAttributeInformation:
    {
        FILE_FS_ATTRIBUTE_INFORMATION *info = irp->AssociatedIrp.SystemBuffer;
        enum mountmgr_fs_type fs_type = get_mountmgr_fs_type(volume->fs_type);
        const WCHAR *fsname;

        if (length < sizeof(FILE_FS_ATTRIBUTE_INFORMATION))
        {
            status = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }

        switch (fs_type)
        {
        case MOUNTMGR_FS_TYPE_ISO9660:
            fsname = L"CDFS";
            info->FileSystemAttributes = FILE_READ_ONLY_VOLUME;
            info->MaximumComponentNameLength = 221;
            break;
        case MOUNTMGR_FS_TYPE_UDF:
            fsname = L"UDF";
            info->FileSystemAttributes = FILE_READ_ONLY_VOLUME | FILE_UNICODE_ON_DISK | FILE_CASE_SENSITIVE_SEARCH;
            info->MaximumComponentNameLength = 255;
            break;
        case MOUNTMGR_FS_TYPE_FAT:
            fsname = L"FAT";
            info->FileSystemAttributes = FILE_CASE_PRESERVED_NAMES; /* FIXME */
            info->MaximumComponentNameLength = 255;
            break;
        case MOUNTMGR_FS_TYPE_FAT32:
            fsname = L"FAT32";
            info->FileSystemAttributes = FILE_CASE_PRESERVED_NAMES; /* FIXME */
            info->MaximumComponentNameLength = 255;
            break;
        default:
            fsname = L"NTFS";
            info->FileSystemAttributes = FILE_CASE_PRESERVED_NAMES | FILE_PERSISTENT_ACLS |
                                         FILE_SUPPORTS_REPARSE_POINTS | FILE_SUPPORTS_OPEN_BY_FILE_ID;
            info->MaximumComponentNameLength = 255;
            break;
        }
        info->FileSystemNameLength = min( wcslen(fsname) * sizeof(WCHAR), length - offsetof( FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName ) );
        memcpy(info->FileSystemName, fsname, info->FileSystemNameLength);
        io->Information = offsetof( FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName ) + info->FileSystemNameLength;
        status = STATUS_SUCCESS;
        break;
    }
    case FileFsFullSizeInformation:
    {
        FILE_FS_FULL_SIZE_INFORMATION *info = irp->AssociatedIrp.SystemBuffer;
        struct size_info size_info = { 0, 0, 0, 0, 0 };
        struct get_volume_size_info_params params = { volume->unix_mount, &size_info };

        if (length < sizeof(FILE_FS_FULL_SIZE_INFORMATION))
        {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        if ((status = MOUNTMGR_CALL( get_volume_size_info, &params )) == STATUS_SUCCESS)
        {
            info->TotalAllocationUnits.QuadPart = size_info.total_allocation_units;
            info->CallerAvailableAllocationUnits.QuadPart = size_info.caller_available_allocation_units;
            info->ActualAvailableAllocationUnits.QuadPart = size_info.actual_available_allocation_units;
            info->SectorsPerAllocationUnit = size_info.sectors_per_allocation_unit;
            info->BytesPerSector = size_info.bytes_per_sector;
            io->Information = sizeof(*info);
            status = STATUS_SUCCESS;
        }

        break;
    }

    case FileFsFullSizeInformationEx:
    {
        FILE_FS_FULL_SIZE_INFORMATION_EX *info = irp->AssociatedIrp.SystemBuffer;
        struct size_info size_info;
        struct get_volume_size_info_params params = { volume->unix_mount, &size_info };

        if (length < sizeof(FILE_FS_FULL_SIZE_INFORMATION_EX))
        {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        if ((status = MOUNTMGR_CALL( get_volume_size_info, &params )) == STATUS_SUCCESS)
        {
            info->ActualTotalAllocationUnits = size_info.total_allocation_units;
            info->ActualAvailableAllocationUnits = size_info.actual_available_allocation_units;
            info->ActualPoolUnavailableAllocationUnits = 0;
            info->CallerAvailableAllocationUnits = size_info.caller_available_allocation_units;
            info->CallerPoolUnavailableAllocationUnits = 0;
            info->UsedAllocationUnits = info->ActualTotalAllocationUnits - info->ActualAvailableAllocationUnits;
            info->CallerTotalAllocationUnits = info->CallerAvailableAllocationUnits + info->UsedAllocationUnits;
            info->TotalReservedAllocationUnits = 0;
            info->VolumeStorageReserveAllocationUnits = 0;
            info->AvailableCommittedAllocationUnits = 0;
            info->PoolAvailableAllocationUnits = 0;
            info->SectorsPerAllocationUnit = size_info.sectors_per_allocation_unit;
            info->BytesPerSector = size_info.bytes_per_sector;
            io->Information = sizeof(*info);
            status = STATUS_SUCCESS;
        }

        break;
    }

    case FileFsDeviceInformation:
    {
        FILE_FS_DEVICE_INFORMATION *info = irp->AssociatedIrp.SystemBuffer;
        struct disk_read_params rp;
        char *unixdev;

        if (length < sizeof(FILE_FS_DEVICE_INFORMATION))
        {
            status = STATUS_INFO_LENGTH_MISMATCH;
            break;
        }
        memset( &rp, 0, sizeof(rp) );
        rp.removable = (unsigned int)-1;
        unixdev = get_whole_disk_unix_device( dev );
        if (unixdev)
        {
            rp.unix_device = unixdev;
            MOUNTMGR_CALL( disk_read, &rp );
            free( unixdev );
        }
        info->DeviceType = FILE_DEVICE_DISK_FILE_SYSTEM;
        info->Characteristics = (rp.removable == 1) ? FILE_REMOVABLE_MEDIA : 0;
        io->Information = sizeof(*info);
        status = STATUS_SUCCESS;
        break;
    }

    default:
        FIXME("Unsupported volume query %x\n", irpsp->Parameters.QueryVolume.FsInformationClass);
        status = STATUS_NOT_SUPPORTED;
        break;
    }

done:
    io->Status = status;
    LeaveCriticalSection( &device_section );
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return status;
}

/* Whole-disk unix device for a disk device: its own unix_device, or one
 * derived from an associated volume's partition device path. Returns a
 * malloc'd string the caller must free, or NULL. */
static char *get_whole_disk_unix_device( struct disk_device *dev )
{
    struct volume *vol;
    char *derived;

    if (dev->unix_device)
    {
        char *derived = strdup( dev->unix_device );
        char *end = derived + strlen( derived );

        /* unix_device may be a partition path (e.g. /dev/sdc1) when this
         * device was created for a volume; strip to the whole disk. */
        if (strstr( derived, "nvme" ) || strstr( derived, "mmcblk" ))
        {
            char *p = end;
            while (p > derived && isdigit( (unsigned char)p[-1] )) p--;
            if (p > derived && p[-1] == 'p') *--p = 0;
        }
        else if (!strncmp( derived, "/dev/sd", 7 ))
        {
            while (end > derived && isdigit( (unsigned char)end[-1] )) *--end = 0;
        }
        TRACE( "whole disk for devnum %u: %s (unix_device %s)\n",
               dev->devnum.DeviceNumber, derived, dev->unix_device );
        return derived;
    }
    TRACE( "no unix_device for devnum %u, deriving from volumes\n", dev->devnum.DeviceNumber );

    LIST_FOR_EACH_ENTRY( vol, &volumes_list, struct volume, entry )
    {
        const char *cand;
        char *end;

        if (!vol->device || !(cand = vol->device->unix_device)) continue;
        if (vol->device->devnum.DeviceNumber != dev->devnum.DeviceNumber) continue;
        if (strncmp( cand, "/dev/sd", 7 ) && strncmp( cand, "/dev/nvme", 9 ) &&
            strncmp( cand, "/dev/mmcblk", 11 )) continue;
        derived = strdup( cand );
        end = derived + strlen( derived );
        if (strstr( derived, "nvme" ) || strstr( derived, "mmcblk" ))
        {
            char *p = end;
            while (p > derived && isdigit( (unsigned char)p[-1] )) p--;
            if (p > derived && p[-1] == 'p') *--p = 0;
        }
        else
        {
            while (end > derived && isdigit( (unsigned char)end[-1] )) *--end = 0;
        }
        TRACE( "derived whole disk for devnum %u: %s\n", dev->devnum.DeviceNumber, derived );
        return derived;
    }
    TRACE( "derivation failed for devnum %u\n", dev->devnum.DeviceNumber );
    return NULL;
}

/* Build a DRIVE_LAYOUT_INFORMATION_EX describing the real partition
 * table of a disk, read through the unixlib. GPT and MBR tables are
 * reported as found; a disk without a recognisable partition table
 * (RAW) yields STATUS_NOT_SUPPORTED, matching the historical behaviour
 * callers expect for bare/ROM devices. */
static NTSTATUS get_drive_layout_ex( struct disk_device *dev, unsigned char *buf,
                                     unsigned int outlen, unsigned int *info_len )
{
    const DWORD PARTITION_STYLE_MBR = 0, PARTITION_STYLE_GPT = 1;
    unsigned char sectors[1024];
    struct disk_read_params params;
    ULONGLONG disk_size = 0;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    char *unixdev;

    *info_len = 0;
    unixdev = get_whole_disk_unix_device( dev );
    if (!unixdev) return STATUS_NOT_SUPPORTED;

    memset( sectors, 0, sizeof(sectors) );
    params.unix_device = unixdev;
    params.offset = 0;
    params.buffer = sectors;
    params.size = sizeof(sectors);
    params.ret_size = 0;
    params.disk_size = &disk_size;
    if (MOUNTMGR_CALL( disk_read, &params )) { free( unixdev ); return STATUS_NOT_SUPPORTED; }

    if (!memcmp( sectors + 512, "EFI PART", 8 ))   /* GPT */
    {
        unsigned char *hdr = sectors + 512;
        ULONGLONG entry_lba = *(ULONGLONG *)(hdr + 72);
        DWORD num_entries = *(DWORD *)(hdr + 80);
        DWORD entry_size = *(DWORD *)(hdr + 84);
        unsigned char *entries;
        DWORD needed, i, used = 0;
        static const unsigned char zero_guid[16];

        if (!entry_size) entry_size = 128;
        if (entry_size < 128 || entry_size > 4096 || num_entries > 1024) goto done;

        entries = malloc( (size_t)num_entries * entry_size );
        if (!entries) { status = STATUS_NO_MEMORY; goto done; }
        memset( entries, 0, (size_t)num_entries * entry_size );
        params.buffer = entries;
        params.size = (unsigned int)((size_t)num_entries * entry_size);
        params.offset = entry_lba * 512;
        params.disk_size = NULL;
        if (MOUNTMGR_CALL( disk_read, &params )) { free( entries ); goto done; }

        /* Only used entries are reported, like Windows: the output size is
         * based on them, so a 4096-byte caller buffer works with 128 slots. */
        for (i = 0; i < num_entries; i++)
            if (memcmp( entries + (size_t)i * entry_size, zero_guid, sizeof(zero_guid) )) used++;
        needed = 48 + used * 144;
        if (outlen < needed) { free( entries ); status = STATUS_BUFFER_TOO_SMALL; goto done; }

        memset( buf, 0, needed );
        *(DWORD *)(buf + 0) = PARTITION_STYLE_GPT;
        memcpy( buf + 8, hdr + 56, 16 );                                   /* DiskId */
        *(ULONGLONG *)(buf + 24) = *(ULONGLONG *)(hdr + 40) * 512;          /* StartingUsableOffset */
        *(ULONGLONG *)(buf + 32) = (*(ULONGLONG *)(hdr + 48) >= *(ULONGLONG *)(hdr + 40))
            ? (*(ULONGLONG *)(hdr + 48) - *(ULONGLONG *)(hdr + 40) + 1) * 512 : 0;
        for (i = 0; i < num_entries; i++)
        {
            unsigned char *e = entries + (size_t)i * entry_size;
            unsigned char *dst;
            ULONGLONG first = *(ULONGLONG *)(e + 32), last = *(ULONGLONG *)(e + 40);
            DWORD n = *(DWORD *)(buf + 4);

            if (!memcmp( e, zero_guid, sizeof(zero_guid) )) continue;
            dst = buf + 48 + (size_t)n * 144;
            *(DWORD *)dst = PARTITION_STYLE_GPT;
            *(ULONGLONG *)(dst + 8) = first * 512;
            *(ULONGLONG *)(dst + 16) = (last >= first) ? (last - first + 1) * 512 : 0;
            *(DWORD *)(dst + 24) = i + 1;
            memcpy( dst + 32, e, 16 );                                      /* PartitionType */
            memcpy( dst + 48, e + 16, 16 );                                 /* PartitionId */
            *(ULONGLONG *)(dst + 64) = *(ULONGLONG *)(e + 48);              /* Attributes */
            memcpy( dst + 72, e + 56, 72 );                                 /* Name */
            *(DWORD *)(buf + 4) = n + 1;
        }
        *(DWORD *)(buf + 40) = num_entries;                                 /* MaxPartitionCount */
        TRACE( "GPT layout: %u entries, %u used\n", num_entries, *(DWORD *)(buf + 4) );
        free( entries );
        *info_len = 48 + *(DWORD *)(buf + 4) * 144;
        status = STATUS_SUCCESS;
    }
    else if (sectors[510] == 0x55 && sectors[511] == 0xAA)                  /* MBR */
    {
        const DWORD needed = 48 + 4 * 144;
        DWORD i;

        if (outlen < needed) { status = STATUS_BUFFER_TOO_SMALL; goto done; }
        memset( buf, 0, needed );
        *(DWORD *)(buf + 0) = PARTITION_STYLE_MBR;
        *(DWORD *)(buf + 4) = 4;
        *(DWORD *)(buf + 8) = *(DWORD *)(sectors + 440);                    /* Mbr.Signature */
        for (i = 0; i < 4; i++)
        {
            unsigned char *e = sectors + 446 + i * 16;
            unsigned char *dst = buf + 48 + (size_t)i * 144;

            *(DWORD *)dst = PARTITION_STYLE_MBR;
            *(ULONGLONG *)(dst + 8) = (ULONGLONG)*(DWORD *)(e + 8) * 512;
            *(ULONGLONG *)(dst + 16) = (ULONGLONG)*(DWORD *)(e + 12) * 512;
            *(DWORD *)(dst + 24) = i + 1;
            dst[32] = e[1];                                                 /* PartitionType */
            dst[33] = e[0];                                                 /* BootIndicator */
            dst[34] = (e[1] != 0);                                          /* RecognizedPartition */
            *(DWORD *)(dst + 36) = *(DWORD *)(e + 8);                       /* HiddenSectors */
        }
        *info_len = needed;
        status = STATUS_SUCCESS;
    }
    else
    {
        /* No partition table: Windows reports an empty RAW layout with
         * success, not an error. Disk tools (e.g. SSD MPTools) rely on
         * being able to address the PhysicalDrive of a blank disk. */
        const DWORD needed = 48;

        if (outlen < needed) { status = STATUS_BUFFER_TOO_SMALL; goto done; }
        memset( buf, 0, needed );
        *(DWORD *)(buf + 0) = 2; /* PARTITION_STYLE_RAW */
        *(DWORD *)(buf + 4) = 0;
        *info_len = needed;
        status = STATUS_SUCCESS;
    }

done:
    free( unixdev );
    return status;
}

static ULONG crc32_gpt( const unsigned char *data, size_t len )
{
    ULONG crc = 0xFFFFFFFF;

    for (size_t i = 0; i < len; i++)
    {
        crc ^= data[i];
        for (int j = 0; j < 8; j++) crc = (crc >> 1) ^ (0xEDB88320 & -(LONG)(crc & 1));
    }
    return ~crc;
}

static NTSTATUS write_unix_sectors( const char *unixdev, ULONGLONG offset,
                                    const void *buffer, unsigned int size )
{
    struct disk_write_params params = { unixdev, offset, buffer, size, 0 };

    return MOUNTMGR_CALL( disk_write, &params );
}

static void build_protective_mbr( unsigned char *sector, ULONGLONG total_sectors )
{
    memset( sector, 0, 512 );
    sector[447] = 0xEE;
    sector[449] = 0x02;
    sector[451] = 0xFF;
    sector[452] = 0xFF;
    sector[453] = 0xFF;
    *(DWORD *)(sector + 454) = 1;
    *(DWORD *)(sector + 458) = (DWORD)min( total_sectors - 1, (ULONGLONG)0xFFFFFFFF );
    sector[510] = 0x55;
    sector[511] = 0xAA;
}

static void build_gpt_header( unsigned char *hdr, ULONGLONG cur_lba, ULONGLONG alt_lba,
                              ULONGLONG first_usable, ULONGLONG last_usable,
                              const unsigned char *disk_guid, ULONGLONG entries_lba,
                              DWORD num_entries, DWORD entry_size, ULONG entries_crc )
{
    memset( hdr, 0, 512 );
    memcpy( hdr, "EFI PART", 8 );
    *(DWORD *)(hdr + 8) = 0x00010000;
    *(DWORD *)(hdr + 12) = 92;
    *(ULONGLONG *)(hdr + 24) = cur_lba;
    *(ULONGLONG *)(hdr + 32) = alt_lba;
    *(ULONGLONG *)(hdr + 40) = first_usable;
    *(ULONGLONG *)(hdr + 48) = last_usable;
    memcpy( hdr + 56, disk_guid, 16 );
    *(ULONGLONG *)(hdr + 72) = entries_lba;
    *(DWORD *)(hdr + 80) = num_entries;
    *(DWORD *)(hdr + 84) = entry_size;
    *(DWORD *)(hdr + 88) = entries_crc;
    *(DWORD *)(hdr + 16) = crc32_gpt( hdr, 92 );
}

/* IOCTL_DISK_DELETE_DRIVE_LAYOUT / CREATE_DISK / SET_DRIVE_LAYOUT[_EX]:
 * write a new partition table (MBR or GPT) to the whole disk. */
static NTSTATUS set_drive_layout( struct disk_device *dev, unsigned char *buf,
                                  unsigned int inlen, ULONG code )
{
    char *unixdev = get_whole_disk_unix_device( dev );
    struct disk_read_params rp;
    ULONGLONG disk_size = 0, total_sectors = 0;
    NTSTATUS status = STATUS_NOT_SUPPORTED;

    if (!unixdev) return STATUS_NOT_SUPPORTED;
    memset( &rp, 0, sizeof(rp) );
    rp.unix_device = unixdev;
    rp.disk_size = &disk_size;
    MOUNTMGR_CALL( disk_read, &rp );
    if (disk_size) total_sectors = disk_size / 512;

    if (code == IOCTL_DISK_DELETE_DRIVE_LAYOUT)
    {
        unsigned char *zeros = malloc( 34 * 512 );

        if (!zeros) { free( unixdev ); return STATUS_NO_MEMORY; }
        memset( zeros, 0, 34 * 512 );
        status = write_unix_sectors( unixdev, 0, zeros, 34 * 512 );
        if (status == STATUS_SUCCESS && total_sectors > 67)
            status = write_unix_sectors( unixdev, (total_sectors - 33) * 512, zeros, 33 * 512 );
        free( zeros );
    }
    else if (code == IOCTL_DISK_CREATE_DISK)
    {
        DWORD style;

        if (inlen < 4) { free( unixdev ); return STATUS_INVALID_PARAMETER; }
        style = *(DWORD *)buf;
        if (style == 0)   /* MBR */
        {
            unsigned char *sector = calloc( 1, 512 );

            if (!sector) { free( unixdev ); return STATUS_NO_MEMORY; }
            if (inlen >= 8) memcpy( sector + 440, buf + 4, 4 );
            sector[510] = 0x55;
            sector[511] = 0xAA;
            status = write_unix_sectors( unixdev, 0, sector, 512 );
            free( sector );
        }
        else if (style == 1 && total_sectors >= 67)   /* GPT */
        {
            DWORD num_entries = (inlen >= 24 && *(DWORD *)(buf + 20))
                                ? min( *(DWORD *)(buf + 20), 1024 ) : 128;
            DWORD entry_sectors = (num_entries * 128 + 511) / 512;
            unsigned char *head = calloc( 1, (2 + entry_sectors) * 512 );
            unsigned char *tail = calloc( 1, (entry_sectors + 1) * 512 );
            unsigned char disk_guid[16] = { 0 };
            ULONG entries_crc;

            if (!head || !tail) { free( head ); free( tail ); free( unixdev ); return STATUS_NO_MEMORY; }
            if (inlen >= 20) memcpy( disk_guid, buf + 4, 16 );
            entries_crc = crc32_gpt( head + 2 * 512, num_entries * 128 );
            build_protective_mbr( head, total_sectors );
            build_gpt_header( head + 512, 1, total_sectors - 1, 34, total_sectors - 34,
                              disk_guid, 2, num_entries, 128, entries_crc );
            build_gpt_header( tail + entry_sectors * 512, total_sectors - 1, 1, 34,
                              total_sectors - 34, disk_guid, total_sectors - 1 - entry_sectors,
                              num_entries, 128, entries_crc );
            status = write_unix_sectors( unixdev, 0, head, (2 + entry_sectors) * 512 );
            if (status == STATUS_SUCCESS)
                status = write_unix_sectors( unixdev, (total_sectors - 1 - entry_sectors) * 512,
                                             tail, (entry_sectors + 1) * 512 );
            free( head );
            free( tail );
        }
        else if (style == 2)   /* RAW: clear any existing partition table */
        {
            unsigned char *zeros = calloc( 1, 34 * 512 );

            if (!zeros) { free( unixdev ); return STATUS_NO_MEMORY; }
            status = write_unix_sectors( unixdev, 0, zeros, 34 * 512 );
            if (status == STATUS_SUCCESS && total_sectors > 67)
                status = write_unix_sectors( unixdev, (total_sectors - 33) * 512, zeros, 33 * 512 );
            free( zeros );
        }
        else status = STATUS_INVALID_DEVICE_REQUEST;
    }
    else if (code == IOCTL_DISK_SET_DRIVE_LAYOUT_EX)
    {
        DWORD style, count;

        if (inlen < 48) { free( unixdev ); return STATUS_INVALID_PARAMETER; }
        style = *(DWORD *)(buf + 0);
        count = *(DWORD *)(buf + 4);
        if (style == 0)   /* MBR */
        {
            unsigned char *sector = calloc( 1, 512 );
            DWORD i, avail = min( count, (inlen - 48) / 144 );

            if (!sector) { free( unixdev ); return STATUS_NO_MEMORY; }
            memcpy( sector + 440, buf + 8, 4 );
            for (i = 0; i < min( avail, 4 ); i++)
            {
                unsigned char *e = buf + 48 + (size_t)i * 144;
                unsigned char *m = sector + 446 + i * 16;

                m[0] = e[33];
                m[1] = e[32];
                *(DWORD *)(m + 8) = (DWORD)(*(ULONGLONG *)(e + 8) / 512);
                *(DWORD *)(m + 12) = (DWORD)(*(ULONGLONG *)(e + 16) / 512);
            }
            sector[510] = 0x55;
            sector[511] = 0xAA;
            status = write_unix_sectors( unixdev, 0, sector, 512 );
            free( sector );
        }
        else if (style == 1 && total_sectors >= 67)   /* GPT */
        {
            DWORD num_entries = *(DWORD *)(buf + 40) ? min( *(DWORD *)(buf + 40), 1024 ) : 128;
            DWORD entry_sectors = (num_entries * 128 + 511) / 512;
            ULONGLONG first_usable = *(ULONGLONG *)(buf + 24) / 512;
            ULONGLONG last_usable = (first_usable * 512 + *(ULONGLONG *)(buf + 32)) / 512 - 1;
            unsigned char *entries = calloc( 1, (size_t)num_entries * 128 );
            unsigned char *head, *tail;
            DWORD i, avail = min( count, (inlen - 48) / 144 );
            ULONG entries_crc;

            if (!entries) { free( unixdev ); return STATUS_NO_MEMORY; }
            if (!first_usable) first_usable = 34;
            if (first_usable < 34) first_usable = 34;
            if (!*(ULONGLONG *)(buf + 32) || last_usable < first_usable || last_usable >= total_sectors - 33)
                last_usable = total_sectors - 34;
            for (i = 0; i < min( avail, num_entries ); i++)
            {
                unsigned char *e = buf + 48 + (size_t)i * 144;
                unsigned char *d = entries + (size_t)i * 128;
                ULONGLONG first = *(ULONGLONG *)(e + 8) / 512;
                ULONGLONG len_bytes = *(ULONGLONG *)(e + 16);

                memcpy( d, e + 32, 16 );
                memcpy( d + 16, e + 48, 16 );
                *(ULONGLONG *)(d + 32) = first;
                *(ULONGLONG *)(d + 40) = len_bytes ? ((*(ULONGLONG *)(e + 8) + len_bytes) / 512 - 1) : first;
                *(ULONGLONG *)(d + 48) = *(ULONGLONG *)(e + 64);
                memcpy( d + 56, e + 72, 72 );
            }
            entries_crc = crc32_gpt( entries, (size_t)num_entries * 128 );
            head = calloc( 1, (2 + entry_sectors) * 512 );
            tail = calloc( 1, (entry_sectors + 1) * 512 );
            if (!head || !tail)
            {
                free( entries );
                free( head );
                free( tail );
                free( unixdev );
                return STATUS_NO_MEMORY;
            }
            build_protective_mbr( head, total_sectors );
            build_gpt_header( head + 512, 1, total_sectors - 1, first_usable, last_usable,
                              buf + 8, 2, num_entries, 128, entries_crc );
            memcpy( head + 2 * 512, entries, (size_t)num_entries * 128 );
            memcpy( tail, entries, (size_t)num_entries * 128 );
            build_gpt_header( tail + entry_sectors * 512, total_sectors - 1, 1,
                              first_usable, last_usable, buf + 8,
                              total_sectors - 1 - entry_sectors, num_entries, 128, entries_crc );
            status = write_unix_sectors( unixdev, 0, head, (2 + entry_sectors) * 512 );
            if (status == STATUS_SUCCESS)
                status = write_unix_sectors( unixdev, (total_sectors - 1 - entry_sectors) * 512,
                                             tail, (entry_sectors + 1) * 512 );
            free( entries );
            free( head );
            free( tail );
        }
        else status = STATUS_INVALID_DEVICE_REQUEST;
    }
    else if (code == IOCTL_DISK_SET_DRIVE_LAYOUT)   /* old non-EX, MBR only */
    {
        DWORD count, i, avail;
        unsigned char *sector;

        if (inlen < 4) { free( unixdev ); return STATUS_INVALID_PARAMETER; }
        count = *(DWORD *)buf;
        avail = min( count, (inlen - 8) / sizeof(PARTITION_INFORMATION) );
        sector = calloc( 1, 512 );
        if (!sector) { free( unixdev ); return STATUS_NO_MEMORY; }
        for (i = 0; i < min( avail, 4 ); i++)
        {
            PARTITION_INFORMATION *p = (PARTITION_INFORMATION *)(buf + 8 + (size_t)i * sizeof(*p));
            unsigned char *m = sector + 446 + i * 16;

            m[0] = p->BootIndicator;
            m[1] = p->PartitionType;
            *(DWORD *)(m + 8) = (DWORD)(p->StartingOffset.QuadPart / 512);
            *(DWORD *)(m + 12) = (DWORD)(p->PartitionLength.QuadPart / 512);
        }
        sector[510] = 0x55;
        sector[511] = 0xAA;
        status = write_unix_sectors( unixdev, 0, sector, 512 );
        free( sector );
    }

    TRACE( "set_drive_layout code %lx style %lu total_sectors %llu status %lx\n",
           code, inlen >= 4 ? *(DWORD *)buf : 0,
           (unsigned long long)total_sectors, status );
    free( unixdev );
    return status;
}

/* Resolve a volume device to its physical disk number, partition
 * starting offset and partition size (for VOLUME_DISK_EXTENTS and
 * FSCTL_GET_RETRIEVAL_POINTERS). */
static NTSTATUS get_volume_extent( struct disk_device *dev, DWORD *disk_number_out,
                                   ULONGLONG *starting_offset_out, ULONGLONG *partition_size_out )
{
    char *whole, *part_path;
    ULONGLONG part_size = 0, starting_offset = 0;
    DWORD disk_number = dev->devnum.DeviceNumber;
    unsigned char *layout = NULL;
    unsigned int layout_len = 0;

    *disk_number_out = disk_number;
    *starting_offset_out = 0;
    *partition_size_out = 0;

    whole = get_whole_disk_unix_device( dev );
    part_path = dev->unix_device;
    if (part_path)
    {
        struct disk_read_params params = { part_path, 0, NULL, 0, 0, &part_size };
        MOUNTMGR_CALL( disk_read, &params );
    }
    if (!whole) return STATUS_NOT_SUPPORTED;

    /* Find the physical drive number for this whole disk by
     * scanning our own volumes list. (IoGetDeviceObjectPointer is
     * a stub in Wine's ntoskrnl: it always succeeds and returns a
     * dummy device, so it cannot be used to enumerate HarddiskN
     * objects.) Wine may have several disk devices for one
     * physical disk (e.g. Harddisk1 -> /dev/sdc and Harddisk2 ->
     * /dev/sdc1); the number Rufus/setupapi use is the
     * PhysicalDrive index of the device representing the whole
     * disk itself, so prefer devices whose unix_device equals the
     * whole-disk path exactly, then the lowest number among the
     * rest. Caller (disk_ioctl) holds device_section. */
    {
        struct volume *vol;
        DWORD exact_min = (DWORD)-1, any_min = (DWORD)-1;

        LIST_FOR_EACH_ENTRY( vol, &volumes_list, struct volume, entry )
        {
            struct disk_device *d = vol->device;
            char *w2;

            if (!d) continue;
            w2 = get_whole_disk_unix_device( d );
            if (!w2) continue;
            TRACE( "extent scan type %d devnum %u unix %s whole %s (want %s)\n",
                   d->type, d->devnum.DeviceNumber,
                   d->unix_device ? d->unix_device : "(null)", w2, whole );
            if (!strcmp( w2, whole ))
            {
                if (d->unix_device && !strcmp( d->unix_device, whole ))
                {
                    if (d->devnum.DeviceNumber < exact_min)
                        exact_min = d->devnum.DeviceNumber;
                }
                else if (d->devnum.DeviceNumber < any_min)
                    any_min = d->devnum.DeviceNumber;
            }
            free( w2 );
        }
        if (exact_min != (DWORD)-1) disk_number = exact_min;
        else if (any_min != (DWORD)-1) disk_number = any_min;
    }

    layout = malloc( 48 + 128 * 144 );
    if (layout && !get_drive_layout_ex( dev, layout, 48 + 128 * 144, &layout_len ) && layout_len >= 48)
    {
        DWORD count = *(DWORD *)(layout + 4), i;
        unsigned int idx = 0;
        unsigned char *idx_entry = NULL;

        /* Partition index encoded in the unix device name (e.g.
         * /dev/sdc2 -> partition 2, nvme0n1p2 -> partition 2). This
         * is a per-disk index and stays correct even when the
         * device node is stale after a layout rewrite (size query
         * fails). Note devnum.PartitionNumber is a global
         * HarddiskVolume index, not a per-disk partition index. */
        if (part_path)
        {
            const char *base = strrchr( part_path, '/' );
            const char *p = base ? base + 1 : part_path;
            const char *end = p + strlen( p );

            while (end > p && isdigit( (unsigned char)end[-1] )) end--;
            if (end > p && end < p + strlen( p ))
            {
                char prev = end[-1];

                if ((prev == 'p' && (strstr( p, "nvme" ) || strstr( p, "mmcblk" ))) ||
                    (isalpha( (unsigned char)prev ) &&
                     (!strncmp( p, "sd", 2 ) || !strncmp( p, "vd", 2 ) || !strncmp( p, "xvd", 3 ))))
                    idx = atoi( end );
            }
        }
        if (idx >= 1 && idx <= count && idx <= 128)
            idx_entry = layout + 48 + (size_t)(idx - 1) * 144;

        /* The layout entry is authoritative for both offset and
         * length. The measured node size can be stale after a
         * layout rewrite (kernel rescan deferred while the drive
         * is open/mounted), which must not override the table. */
        if (idx_entry)
        {
            starting_offset = *(ULONGLONG *)(idx_entry + 8);
            if (*(ULONGLONG *)(idx_entry + 16)) part_size = *(ULONGLONG *)(idx_entry + 16);
        }
        else
        {
            for (i = 0; i < count && i < 128; i++)
            {
                unsigned char *e = layout + 48 + (size_t)i * 144;

                if (part_size && *(ULONGLONG *)(e + 16) == part_size)
                {
                    starting_offset = *(ULONGLONG *)(e + 8);
                    break;
                }
            }
        }
    }
    free( layout );
    free( whole );

    TRACE( "volume extent type %d devnum %u partnum %u unix %s -> disk %u "
           "offset %llu len %llu\n", dev->type, dev->devnum.DeviceNumber,
           dev->devnum.PartitionNumber, dev->unix_device ? dev->unix_device : "(null)",
           disk_number, (unsigned long long)starting_offset,
           (unsigned long long)part_size );
    *disk_number_out = disk_number;
    *starting_offset_out = starting_offset;
    *partition_size_out = part_size;
    return STATUS_SUCCESS;
}

/* Synchronously (re)create mountmgr volumes for the partitions
 * currently in a disk's partition table. This is what Windows
 * does for IOCTL_DISK_UPDATE_PROPERTIES (which Rufus issues via
 * RefreshDriveLayout after CREATE_DISK/SET_DRIVE_LAYOUT): the
 * volume list must reflect the new table before the ioctl
 * returns, not whenever udisks events happen to arrive. Existing
 * volumes keep their GUID identity; missing ones are created
 * with a stable GUID (GPT PartitionId, or a deterministic hash
 * of disk+offset for MBR). Caller holds device_section (via
 * disk_ioctl); add_volume re-enters it recursively. */
static void rescan_disk_volumes( struct disk_device *dev )
{
    char *whole = get_whole_disk_unix_device( dev );
    unsigned char *layout;
    unsigned int layout_len = 0;
    DWORD count, i;

    if (!whole) return;
    layout = malloc( 48 + 128 * 144 );
    if (!layout) { free( whole ); return; }
    if (get_drive_layout_ex( dev, layout, 48 + 128 * 144, &layout_len ) || layout_len < 48)
    {
        free( layout );
        free( whole );
        return;
    }
    count = *(DWORD *)(layout + 4);

    for (i = 0; i < count && i < 128; i++)
    {
        unsigned char *e = layout + 48 + (size_t)i * 144;
        ULONGLONG len = *(ULONGLONG *)(e + 16);
        char part_path[256], udi[512];
        struct get_mount_point_params mpparams;
        struct volume *vol;
        GUID guid;
        const char *mount_point;
        char *mnt_copy = NULL;
        BOOL exists = FALSE;

        if (!len) continue;
        if (strstr( whole, "nvme" ) || strstr( whole, "mmcblk" ))
            snprintf( part_path, sizeof(part_path), "%sp%u", whole, i + 1 );
        else
            snprintf( part_path, sizeof(part_path), "%s%u", whole, i + 1 );

        LIST_FOR_EACH_ENTRY( vol, &volumes_list, struct volume, entry )
        {
            if (vol->device && vol->device->unix_device &&
                !strcmp( vol->device->unix_device, part_path ))
            {
                refresh_volume_mount( vol );
                exists = TRUE;
                break;
            }
        }
        if (exists) continue;

        memset( &mpparams, 0, sizeof(mpparams) );
        mpparams.unix_device = part_path;
        mount_point = part_path;
        if (!MOUNTMGR_CALL( get_mount_point, &mpparams ) && mpparams.mount_point[0])
        {
            mnt_copy = strdup( mpparams.mount_point );
            mount_point = mnt_copy;
        }

        /* Windows mountmgr generates the volume GUID name randomly
         * once and persists it in the MountedDevices registry
         * database keyed by disk identity + partition offset, so
         * it survives formatting and repartitioning at the same
         * offset (it is NOT the GPT PartitionId). Mirror that
         * observable persistence with a deterministic hash of
         * disk serial (falling back to the whole-disk path) and
         * partition offset. */
        {
            ULONGLONG off = *(ULONGLONG *)(e + 8);
            unsigned long hash = 2166136261u;
            const char *p;
            const char *disk_id = (dev->disk_serial && dev->disk_serial[0])
                                  ? dev->disk_serial : whole;

            for (p = disk_id; *p; p++) { hash ^= (unsigned char)*p; hash *= 16777619u; }
            hash ^= (unsigned long)(off & 0xffffffff) + (unsigned long)(off >> 32) * 31u;
            hash *= 16777619u;
            memset( &guid, 0, sizeof(guid) );
            guid.Data1 = hash;
            guid.Data2 = (WORD)(hash >> 16);
            guid.Data3 = (WORD)(hash >> 8) ^ 0x4000;
            guid.Data4[0] = 0x80;
            guid.Data4[1] = (BYTE)(hash >> 24);
            guid.Data4[2] = (BYTE)(off >> 40);
            if (!guid.Data1 && !guid.Data2 && !guid.Data3) guid.Data1 = 1;
        }

        snprintf( udi, sizeof(udi), "/org/freedesktop/UDisks2/block_devices/%s",
                  strrchr( part_path, '/' ) ? strrchr( part_path, '/' ) + 1 : part_path );
        TRACE( "rescan: creating volume %s (guid %s) mount %s\n",
               part_path, debugstr_guid( &guid ), mount_point );
        add_volume( udi, part_path, mount_point, DEVICE_HARDDISK_VOL, &guid, "", NULL, NULL );
        free( mnt_copy );
    }
    free( layout );
    free( whole );
}

static NTSTATUS WINAPI disk_ioctl( DEVICE_OBJECT *device, IRP *irp )
{
    IO_STACK_LOCATION *irpsp = IoGetCurrentIrpStackLocation( irp );
    struct disk_device *dev = device->DeviceExtension;
    NTSTATUS status;

    TRACE( "ioctl %lx insize %lu outsize %lu\n",
           irpsp->Parameters.DeviceIoControl.IoControlCode,
           irpsp->Parameters.DeviceIoControl.InputBufferLength,
           irpsp->Parameters.DeviceIoControl.OutputBufferLength );

    EnterCriticalSection( &device_section );

    switch(irpsp->Parameters.DeviceIoControl.IoControlCode)
    {
    case IOCTL_DISK_GET_DRIVE_GEOMETRY:
    {
        DISK_GEOMETRY info;
        DWORD len = min( sizeof(info), irpsp->Parameters.DeviceIoControl.OutputBufferLength );

        info.Cylinders.QuadPart = 10000;
        info.MediaType = (dev->devnum.DeviceType == FILE_DEVICE_DISK) ? FixedMedia : RemovableMedia;
        info.TracksPerCylinder = 255;
        info.SectorsPerTrack = 63;
        info.BytesPerSector = 512;
        memcpy( irp->AssociatedIrp.SystemBuffer, &info, len );
        irp->IoStatus.Information = len;
        status = STATUS_SUCCESS;
        break;
    }
    case IOCTL_DISK_GET_DRIVE_GEOMETRY_EX:
    {
        DISK_GEOMETRY_EX info;
        unsigned char *out = irp->AssociatedIrp.SystemBuffer;
        DWORD outlen = irpsp->Parameters.DeviceIoControl.OutputBufferLength;
        DWORD len = min( sizeof(info), outlen );
        DWORD base = offsetof( DISK_GEOMETRY_EX, Data );
        unsigned char *layout = NULL;
        unsigned int layout_len = 0;
        DWORD part_count = 0, part_bytes = 0;

        info.Geometry.Cylinders.QuadPart = 10000;
        info.Geometry.MediaType = (dev->devnum.DeviceType == FILE_DEVICE_DISK) ? FixedMedia : RemovableMedia;
        info.Geometry.TracksPerCylinder = 255;
        info.Geometry.SectorsPerTrack = 63;
        info.Geometry.BytesPerSector = 512;
        info.DiskSize.QuadPart = info.Geometry.Cylinders.QuadPart * info.Geometry.TracksPerCylinder *
                                 info.Geometry.SectorsPerTrack * info.Geometry.BytesPerSector;
        {
            char *unixdev = get_whole_disk_unix_device( dev );
            if (unixdev)
            {
                struct disk_read_params params = { unixdev, 0, NULL, 0, 0, NULL };
                ULONGLONG real_size = 0;
                params.disk_size = &real_size;
                if (!MOUNTMGR_CALL( disk_read, &params ) && real_size)
                    info.DiskSize.QuadPart = real_size;
                free( unixdev );
            }
        }
        info.Data[0]  = 0;
        memcpy( out, &info, len );

        /* Rufus and other tools read the partition style/count from the
         * PARTITION_INFORMATION_EX array stored in Data[] right after the
         * geometry, followed by DISK_DETECTION_INFO. Fill both from the
         * same layout reported by IOCTL_DISK_GET_DRIVE_LAYOUT_EX. */
        layout = malloc( 48 + 128 * 144 );
        if (layout && !get_drive_layout_ex( dev, layout, 48 + 128 * 144, &layout_len ) && layout_len >= 48)
        {
            part_count = *(DWORD *)(layout + 4);
            part_bytes = part_count * 144;
            if (outlen > base)
            {
                DWORD copy = min( part_bytes, outlen - base );
                memset( out + base, 0, outlen - base );
                memcpy( out + base, layout + 48, copy );
                if (outlen >= base + part_bytes + 8)
                {
                    *(DWORD *)(out + base + part_bytes) = 1;     /* DETECTION_TYPE_DISK */
                    *(DWORD *)(out + base + part_bytes + 4) = 2; /* DetectIoctl */
                }
            }
        }
        free( layout );
        irp->IoStatus.Information = min( outlen, base + part_bytes + 24 );
        if (irp->IoStatus.Information < len) irp->IoStatus.Information = len;
        status = STATUS_SUCCESS;
        break;
    }
    case IOCTL_STORAGE_GET_DEVICE_NUMBER:
    {
        DWORD len = min( sizeof(dev->devnum), irpsp->Parameters.DeviceIoControl.OutputBufferLength );

        memcpy( irp->AssociatedIrp.SystemBuffer, &dev->devnum, len );
        irp->IoStatus.Information = len;
        status = STATUS_SUCCESS;
        break;
    }
    case IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS:
    {
        VOLUME_DISK_EXTENTS info = { 0 };
        DWORD disk_number;
        ULONGLONG starting_offset, part_size;

        if (!dev->volume)
        {
            status = STATUS_INVALID_DEVICE_REQUEST;
            break;
        }

        if (irpsp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(info))
        {
            TRACE( "len %lu is too small.\n", irpsp->Parameters.DeviceIoControl.OutputBufferLength );
            status = STATUS_INVALID_PARAMETER;
            break;
        }

        get_volume_extent( dev, &disk_number, &starting_offset, &part_size );
        info.NumberOfDiskExtents = 1;
        info.Extents[0].DiskNumber = disk_number;
        info.Extents[0].StartingOffset.QuadPart = starting_offset;
        info.Extents[0].ExtentLength.QuadPart = part_size;

        memcpy( irp->AssociatedIrp.SystemBuffer, &info, sizeof(info) );
        irp->IoStatus.Information = sizeof(info);
        status = STATUS_SUCCESS;
        break;
    }
    case IOCTL_STORAGE_QUERY_PROPERTY:
        status = query_property( dev, irp );
        break;
    case IOCTL_DISK_GET_DRIVE_LAYOUT_EX:
    {
        unsigned int info_len = 0;

        status = get_drive_layout_ex( dev, irp->AssociatedIrp.SystemBuffer,
                                      irpsp->Parameters.DeviceIoControl.OutputBufferLength,
                                      &info_len );
        irp->IoStatus.Information = (status == STATUS_SUCCESS) ? info_len : 0;
        break;
    }
    case IOCTL_DISK_DELETE_DRIVE_LAYOUT:
    case IOCTL_DISK_CREATE_DISK:
    case IOCTL_DISK_SET_DRIVE_LAYOUT_EX:
    case IOCTL_DISK_SET_DRIVE_LAYOUT:
        status = set_drive_layout( dev, irp->AssociatedIrp.SystemBuffer,
                                   irpsp->Parameters.DeviceIoControl.InputBufferLength,
                                   irpsp->Parameters.DeviceIoControl.IoControlCode );
        break;
    case IOCTL_DISK_GET_LENGTH_INFO:
    {
        if (irpsp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(ULONGLONG))
            status = STATUS_BUFFER_TOO_SMALL;
        else
        {
            char *unixdev = get_whole_disk_unix_device( dev );
            ULONGLONG disk_size = 0;

            if (!unixdev) status = STATUS_NOT_SUPPORTED;
            else
            {
                struct disk_read_params params = { unixdev, 0, NULL, 0, 0, &disk_size };

                status = MOUNTMGR_CALL( disk_read, &params );
                if (!status && disk_size)
                {
                    *(ULONGLONG *)irp->AssociatedIrp.SystemBuffer = disk_size;
                    irp->IoStatus.Information = sizeof(ULONGLONG);
                }
                else if (!status) status = STATUS_NOT_SUPPORTED;
                free( unixdev );
            }
        }
        break;
    }
    case IOCTL_DISK_UPDATE_PROPERTIES:
        /* Windows re-reads the partition table synchronously here
         * and creates/removes volume devices to match before
         * returning. Do the create/refresh half (stale volumes are
         * cleaned up by the udisks remove path); this is what
         * Rufus RefreshDriveLayout relies on after repartitioning. */
        rescan_disk_volumes( dev );
        irp->IoStatus.Information = 0;
        status = STATUS_SUCCESS;
        break;
    case IOCTL_DISK_PERFORMANCE:
    {
        /* DISK_PERFORMANCE is not defined in Wine headers; layout
         * matches the Windows struct (56 bytes). */
        struct disk_performance
        {
            LARGE_INTEGER BytesRead;
            LARGE_INTEGER BytesWritten;
            LARGE_INTEGER ReadTime;
            LARGE_INTEGER WriteTime;
            LARGE_INTEGER IdleTime;
            ULONG ReadCount;
            ULONG WriteCount;
            LARGE_INTEGER QueryTime;
        };

        if (irpsp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(struct disk_performance))
            status = STATUS_BUFFER_TOO_SMALL;
        else
        {
            /* No per-disk I/O counters are tracked; report zeros
             * (a just-booted disk) instead of NOT_SUPPORTED so
             * polling callers (LibreHardwareMonitor) work. */
            memset( irp->AssociatedIrp.SystemBuffer, 0, sizeof(struct disk_performance) );
            irp->IoStatus.Information = sizeof(struct disk_performance);
            status = STATUS_SUCCESS;
        }
        break;
    }
    case IOCTL_DISK_IS_WRITABLE:
    {
        char *unixdev = get_whole_disk_unix_device( dev );

        if (!unixdev) status = STATUS_NOT_SUPPORTED;
        else
        {
            struct disk_write_params params = { unixdev, 0, NULL, 0, 0 };

            status = MOUNTMGR_CALL( disk_write, &params ) ? STATUS_MEDIA_WRITE_PROTECTED : STATUS_SUCCESS;
            free( unixdev );
        }
        irp->IoStatus.Information = 0;
        break;
    }
    case FSCTL_DISMOUNT_VOLUME:
    {
        struct dismount_params params = {0};

        if (!dev->volume || !dev->volume->unix_mount)
        {
            /* FSCTL_DISMOUNT_VOLUME on a whole drive or an unmounted volume
             * apparently succeeds and does nothing on Windows */
            status = STATUS_SUCCESS;
            break;
        }

        params.unix_device = dev->unix_device;
        params.unix_mount = dev->volume->unix_mount;
        status = MOUNTMGR_CALL( dismount, &params );
        break;
    }
    case FSCTL_GET_RETRIEVAL_POINTERS:
    {
        RETRIEVAL_POINTERS_BUFFER *buffer = (RETRIEVAL_POINTERS_BUFFER *)irp->UserBuffer;
        struct size_info size_info = { 0, 0, 0, 0, 0 };
        struct get_volume_size_info_params params;
        ULONGLONG starting_offset, part_size, cluster_bytes = 512, starting_vcn;
        DWORD disk_number;

        if (!dev->volume)
        {
            status = STATUS_INVALID_DEVICE_REQUEST;
            break;
        }

        if (irpsp->Parameters.DeviceIoControl.OutputBufferLength < sizeof(RETRIEVAL_POINTERS_BUFFER))
        {
            status = STATUS_BUFFER_TOO_SMALL;
            break;
        }

        starting_vcn = buffer->StartingVcn.QuadPart;
        get_volume_extent( dev, &disk_number, &starting_offset, &part_size );
        params.unix_mount = dev->volume->unix_mount;
        params.info = &size_info;
        if (dev->volume->unix_mount &&
            !MOUNTMGR_CALL( get_volume_size_info, &params ) &&
            size_info.bytes_per_sector && size_info.sectors_per_allocation_unit)
            cluster_bytes = (ULONGLONG)size_info.bytes_per_sector * size_info.sectors_per_allocation_unit;

        buffer->ExtentCount = 1;
        buffer->StartingVcn.QuadPart = starting_vcn;
        buffer->Extents[0].Lcn.QuadPart = starting_offset / cluster_bytes + starting_vcn;
        buffer->Extents[0].NextVcn.QuadPart = starting_vcn + (cluster_bytes ? part_size / cluster_bytes : 0);
        irp->IoStatus.Information = sizeof(RETRIEVAL_POINTERS_BUFFER);
        status = STATUS_SUCCESS;
        break;
    }
    case FSCTL_IS_VOLUME_MOUNTED:
    {
        if (irpsp->Parameters.DeviceIoControl.OutputBufferLength >= sizeof(BOOL))
        {
            *(BOOL *)irp->AssociatedIrp.SystemBuffer = (dev->volume != NULL);
            irp->IoStatus.Information = sizeof(BOOL);
        }
        else
            irp->IoStatus.Information = 0;
        status = STATUS_SUCCESS;
        break;
    }
    case FSCTL_LOCK_VOLUME:
        dev->lock_count++;
        status = STATUS_SUCCESS;
        break;
    case FSCTL_UNLOCK_VOLUME:
        if (dev->lock_count) dev->lock_count--;
        status = STATUS_SUCCESS;
        break;
    case FSCTL_ALLOW_EXTENDED_DASD_IO:
        /* Wine imposes no DASD boundary checks, so this is a no-op. */
        status = STATUS_SUCCESS;
        break;
    case IOCTL_STORAGE_CHECK_VERIFY:
    case IOCTL_STORAGE_CHECK_VERIFY2:
    case IOCTL_DISK_CHECK_VERIFY:
        /* The device object exists, so media is present. */
        status = STATUS_SUCCESS;
        break;
    case SMART_RCV_DRIVE_DATA:
    {
        struct smart_rcv_params params;
        char *unixdev = get_whole_disk_unix_device( dev );

        params.unix_device = unixdev;
        params.input = irp->AssociatedIrp.SystemBuffer;
        params.output = irp->AssociatedIrp.SystemBuffer;
        params.input_size = irpsp->Parameters.DeviceIoControl.InputBufferLength;
        params.output_size = irpsp->Parameters.DeviceIoControl.OutputBufferLength;
        params.ret_size = 0;
        if (unixdev) status = MOUNTMGR_CALL( smart_rcv_drive_data, &params );
        else status = STATUS_INVALID_DEVICE_REQUEST;
        irp->IoStatus.Information = params.ret_size;
        free( unixdev );
        break;
    }
    case IOCTL_SCSI_PASS_THROUGH:
    case IOCTL_ATA_PASS_THROUGH:
    case IOCTL_ATA_PASS_THROUGH_DIRECT:
    {
        struct disk_pass_params params;
        const char *unixdev = dev->unix_device;
        char *derived = NULL;

        /* Whole-disk devices have no unix_device of their own; derive it
         * from an associated volume's partition device path. */
        if (!unixdev)
        {
            struct volume *vol;
            LIST_FOR_EACH_ENTRY( vol, &volumes_list, struct volume, entry )
            {
                const char *cand;
                if (!vol->device || !(cand = vol->device->unix_device)) continue;
                if (vol->device->devnum.DeviceNumber != dev->devnum.DeviceNumber) continue;
                if (strncmp( cand, "/dev/sd", 7 ) && strncmp( cand, "/dev/nvme", 9 ) &&
                    strncmp( cand, "/dev/mmcblk", 11 )) continue;
                derived = strdup( cand );
                break;
            }
            if (derived)
            {
                char *end = derived + strlen(derived);
                if (strstr( derived, "nvme" ) || strstr( derived, "mmcblk" ))
                {
                    char *p = end;
                    while (p > derived && isdigit((unsigned char)p[-1])) p--;
                    if (p > derived && p[-1] == 'p') *--p = 0;
                }
                else
                {
                    while (end > derived && isdigit((unsigned char)end[-1])) *--end = 0;
                }
                unixdev = derived;
            }
        }

        params.unix_device = unixdev;
        params.code = irpsp->Parameters.DeviceIoControl.IoControlCode;
        params.input = irp->AssociatedIrp.SystemBuffer;
        params.output = irp->AssociatedIrp.SystemBuffer;
        params.input_size = irpsp->Parameters.DeviceIoControl.InputBufferLength;
        params.output_size = irpsp->Parameters.DeviceIoControl.OutputBufferLength;
        params.ret_size = 0;
#ifdef _WIN64
        params.wow64 = IoIs32bitProcess( irp );
#else
        params.wow64 = FALSE;
#endif
        status = MOUNTMGR_CALL( disk_pass_through, &params );
        irp->IoStatus.Information = params.ret_size;
        free( derived );
        break;
    }
    default:
    {
        ULONG code = irpsp->Parameters.DeviceIoControl.IoControlCode;

        if (dev->type == DEVICE_CDROM || dev->type == DEVICE_DVD)
        {
            struct cdrom_ioctl_params params;

            params.cdrom = irpsp->FileObject->FsContext;
            params.code = code;
            params.input_size = irpsp->Parameters.DeviceIoControl.InputBufferLength;
            params.output_size = irpsp->Parameters.DeviceIoControl.OutputBufferLength;
            params.input = irp->AssociatedIrp.SystemBuffer;
            params.output = irp->UserBuffer;
#ifdef _WIN64
            params.wow64 = IoIs32bitProcess( irp );
#else
            params.wow64 = FALSE;
#endif
            status = MOUNTMGR_CALL( cdrom_ioctl, &params );
            irp->IoStatus.Information = params.ret_size;
            break;
        }

        FIXME("Unsupported ioctl %lx (device=%lx access=%lx func=%lx method=%lx)\n",
              code, code >> 16, (code >> 14) & 3, (code >> 2) & 0xfff, code & 3);
        status = STATUS_NOT_SUPPORTED;
        break;
    }
    }

    irp->IoStatus.Status = status;
    LeaveCriticalSection( &device_section );
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return status;
}

static NTSTATUS WINAPI disk_create( DEVICE_OBJECT *device, IRP *irp )
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation( irp );
    struct disk_device *dev = device->DeviceExtension;
    NTSTATUS status;

    /* Filesystem-style relative opens on a raw block device would
     * fall through to raw sector reads/writes below and corrupt
     * the filesystem. Refuse them cleanly; proper file access goes
     * through the dosdevices unix path translation. */
    if (dev->type != DEVICE_CDROM && dev->type != DEVICE_DVD &&
        stack->FileObject->FileName.Length && dev->unix_device &&
        !strncmp( dev->unix_device, "/dev/", 5 ))
    {
        TRACE( "refusing relative open (namelen %u) on block device %s\n",
               stack->FileObject->FileName.Length, dev->unix_device );
        status = STATUS_NOT_SUPPORTED;
    }
    else if (dev->type == DEVICE_CDROM || dev->type == DEVICE_DVD)
    {
        struct cdrom_open_params params =
        {
            .unix_device = dev->unix_device,
            .access = stack->Parameters.Create.SecurityContext->DesiredAccess,
        };
        if (!(status = MOUNTMGR_CALL( cdrom_open, &params )))
            stack->FileObject->FsContext = params.cdrom;
    }
    else
        status = STATUS_SUCCESS;

    irp->IoStatus.Status = status;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return status;
}

static NTSTATUS WINAPI disk_close( DEVICE_OBJECT *device, IRP *irp )
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation( irp );
    struct disk_device *dev = device->DeviceExtension;
    NTSTATUS status;

    if (dev->type == DEVICE_CDROM || dev->type == DEVICE_DVD)
        status = MOUNTMGR_CALL( cdrom_close, stack->FileObject->FsContext );
    else
        status = STATUS_SUCCESS;

    irp->IoStatus.Status = status;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return status;
}

static NTSTATUS WINAPI disk_read( DEVICE_OBJECT *device, IRP *irp )
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation( irp );
    struct disk_device *dev = device->DeviceExtension;
    NTSTATUS status;

    TRACE( "read size %lu offset %I64d\n",
           stack->Parameters.Read.Length, stack->Parameters.Read.ByteOffset.QuadPart );

    if (dev->type == DEVICE_CDROM || dev->type == DEVICE_DVD)
    {
        struct cdrom_read_params params;

        params.cdrom = stack->FileObject->FsContext;
        params.output = irp->AssociatedIrp.SystemBuffer;
        params.offset = stack->Parameters.Read.ByteOffset.QuadPart;
        params.size = stack->Parameters.Read.Length;
        if (!(status = MOUNTMGR_CALL( cdrom_read, &params )))
            stack->FileObject->CurrentByteOffset.QuadPart += params.ret_size;
        irp->IoStatus.Information = params.ret_size;
    }
    else if (dev->type == DEVICE_HARDDISK || dev->type == DEVICE_HARDDISK_VOL ||
             dev->type == DEVICE_UNKNOWN)
    {
        /* Raw read/write on a harddisk device object (physical drive or
         * volume): serve from the whole-disk unix device, adding the
         * partition start offset for volume devices. */
        char *unixdev = get_whole_disk_unix_device( dev );

        if (!unixdev) status = STATUS_NOT_SUPPORTED;
        else
        {
            struct disk_read_params params;
            ULONGLONG base = 0;

            if (dev->type == DEVICE_HARDDISK_VOL && dev->volume)
            {
                DWORD disk_number;
                ULONGLONG start, part_size;

                if (!get_volume_extent( dev, &disk_number, &start, &part_size ))
                    base = start;
            }
            memset( &params, 0, sizeof(params) );
            params.unix_device = unixdev;
            params.offset = (ULONGLONG)stack->Parameters.Read.ByteOffset.QuadPart + base;
            params.buffer = irp->AssociatedIrp.SystemBuffer ? irp->AssociatedIrp.SystemBuffer
                                                            : irp->UserBuffer;
            params.size = stack->Parameters.Read.Length;
            status = MOUNTMGR_CALL( disk_read, &params );
            TRACE( "read done type %d devnum %u status %lx ret %u base %llu\n",
                   dev->type, dev->devnum.DeviceNumber, status, params.ret_size,
                   (unsigned long long)base );
            if (!status) stack->FileObject->CurrentByteOffset.QuadPart += params.ret_size;
            irp->IoStatus.Information = params.ret_size;
            free( unixdev );
        }
    }
    else
    {
        status = STATUS_INVALID_DEVICE_REQUEST;
    }

    irp->IoStatus.Status = status;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return status;
}

static NTSTATUS WINAPI disk_write( DEVICE_OBJECT *device, IRP *irp )
{
    IO_STACK_LOCATION *stack = IoGetCurrentIrpStackLocation( irp );
    struct disk_device *dev = device->DeviceExtension;
    NTSTATUS status;

    TRACE( "write size %lu offset %I64d\n",
           stack->Parameters.Write.Length, stack->Parameters.Write.ByteOffset.QuadPart );

    if (dev->type == DEVICE_HARDDISK || dev->type == DEVICE_HARDDISK_VOL ||
        dev->type == DEVICE_UNKNOWN)
    {
        char *unixdev = get_whole_disk_unix_device( dev );

        if (!unixdev) status = STATUS_NOT_SUPPORTED;
        else
        {
            struct disk_write_params params;
            ULONGLONG base = 0;

            if (dev->type == DEVICE_HARDDISK_VOL && dev->volume)
            {
                DWORD disk_number;
                ULONGLONG start, part_size;

                if (!get_volume_extent( dev, &disk_number, &start, &part_size ))
                    base = start;
            }
            params.unix_device = unixdev;
            params.offset = (ULONGLONG)stack->Parameters.Write.ByteOffset.QuadPart + base;
            params.buffer = irp->AssociatedIrp.SystemBuffer ? irp->AssociatedIrp.SystemBuffer
                                                            : irp->UserBuffer;
            params.size = stack->Parameters.Write.Length;
            params.ret_size = 0;

            status = MOUNTMGR_CALL( disk_write, &params );
            TRACE( "write done type %d devnum %u status %lx ret %u base %llu\n",
                   dev->type, dev->devnum.DeviceNumber, status, params.ret_size,
                   (unsigned long long)base );
            if (!status) stack->FileObject->CurrentByteOffset.QuadPart += params.ret_size;
            irp->IoStatus.Information = params.ret_size;
            free( unixdev );
        }
    }
    else status = STATUS_INVALID_DEVICE_REQUEST;

    irp->IoStatus.Status = status;
    IoCompleteRequest( irp, IO_NO_INCREMENT );
    return status;
}

/* driver entry point for the harddisk driver */
NTSTATUS WINAPI disk_driver_entry( DRIVER_OBJECT *driver, UNICODE_STRING *path )
{
    struct disk_device *device;

    disk_driver = driver;
    driver->MajorFunction[IRP_MJ_CREATE] = disk_create;
    driver->MajorFunction[IRP_MJ_CLOSE] = disk_close;
    driver->MajorFunction[IRP_MJ_READ] = disk_read;
    driver->MajorFunction[IRP_MJ_WRITE] = disk_write;
    driver->MajorFunction[IRP_MJ_DEVICE_CONTROL] = disk_ioctl;
    driver->MajorFunction[IRP_MJ_FILE_SYSTEM_CONTROL] = disk_ioctl;
    driver->MajorFunction[IRP_MJ_QUERY_VOLUME_INFORMATION] = disk_query_volume;

    /* create a harddisk0 device that isn't assigned to any drive */
    create_disk_device( DEVICE_HARDDISK, &device, NULL );

    create_drive_devices();

    return STATUS_SUCCESS;
}


/* create a serial or parallel port */
static BOOL create_port_device( DRIVER_OBJECT *driver, int n, const char *unix_path,
                                const char *dosdevices_path, HKEY *windows_ports_key )
{
    const WCHAR *dos_name_format, *nt_name_format, *reg_value_format, *symlink_format, *default_device;
    WCHAR dos_name[7], reg_value[256], nt_buffer[32], symlink_buffer[32];
    UNICODE_STRING nt_name, symlink_name, default_name;
    DEVICE_OBJECT *dev_obj;
    NTSTATUS status;
    const WCHAR *windows_ports_key_name;
    struct set_dosdev_symlink_params params = { dosdevices_path, unix_path };

    /* create DOS device */
    if (MOUNTMGR_CALL( set_dosdev_symlink, &params )) return FALSE;

    if (driver == serial_driver)
    {
        dos_name_format = L"COM%u";
        nt_name_format = L"\\Device\\Serial%u";
        reg_value_format = L"COM%u";
        symlink_format = L"\\DosDevices\\COM%u";
        default_device = L"\\DosDevices\\AUX";
        windows_ports_key_name = L"HARDWARE\\DEVICEMAP\\SERIALCOMM";
    }
    else
    {
        assert( driver == parallel_driver );
        dos_name_format = L"LPT%u";
        nt_name_format = L"\\Device\\Parallel%u";
        reg_value_format = L"\\DosDevices\\LPT%u";
        symlink_format = L"\\DosDevices\\LPT%u";
        default_device = L"\\DosDevices\\PRN";
        windows_ports_key_name = L"HARDWARE\\DEVICEMAP\\PARALLEL PORTS";
    }

    swprintf( dos_name, ARRAY_SIZE(dos_name), dos_name_format, n );

    /* create NT device */
    swprintf( nt_buffer, ARRAY_SIZE(nt_buffer), nt_name_format, n - 1 );
    RtlInitUnicodeString( &nt_name, nt_buffer );
    status = IoCreateDevice( driver, 0, &nt_name, 0, 0, FALSE, &dev_obj );
    if (status != STATUS_SUCCESS)
    {
        FIXME( "IoCreateDevice %s got %lx\n", debugstr_w(nt_name.Buffer), status );
        return FALSE;
    }
    swprintf( symlink_buffer, ARRAY_SIZE(symlink_buffer), symlink_format, n );
    RtlInitUnicodeString( &symlink_name, symlink_buffer );
    IoCreateSymbolicLink( &symlink_name, &nt_name );
    if (n == 1)
    {
        RtlInitUnicodeString( &default_name, default_device );
        IoCreateSymbolicLink( &default_name, &symlink_name );
    }

    /* TODO: store information about the Unix device in the NT device */

    /* create registry entry */
    if (!*windows_ports_key)
        RegCreateKeyExW( HKEY_LOCAL_MACHINE, windows_ports_key_name, 0, NULL, REG_OPTION_VOLATILE,
                         KEY_ALL_ACCESS, NULL, windows_ports_key, NULL );

    swprintf( reg_value, ARRAY_SIZE(reg_value), reg_value_format, n );
    RegSetValueExW( *windows_ports_key, nt_name.Buffer, 0, REG_SZ,
                    (BYTE *)reg_value, (lstrlenW( reg_value ) + 1) * sizeof(WCHAR) );

    return TRUE;
}

/* find and create serial or parallel ports */
static void create_port_devices( DRIVER_OBJECT *driver, const char *devices )
{
    const char *dosdev_fmt;
    char dosdev[8];
    HKEY wine_ports_key = NULL, windows_ports_key = NULL;
    char unix_path[256];
    const WCHAR *port_prefix;
    WCHAR reg_value[256];
    BOOL used[MAX_PORTS];
    WCHAR port[7];
    DWORD port_len, type, size;
    int i, n;

    if (driver == serial_driver)
    {
        dosdev_fmt = "com%u";
        port_prefix = L"COM";
    }
    else
    {
        dosdev_fmt = "lpt%u";
        port_prefix = L"LPT";
    }

    /* @@ Wine registry key: HKLM\Software\Wine\Ports */

    RegCreateKeyExW( HKEY_LOCAL_MACHINE, L"Software\\Wine\\Ports", 0, NULL, 0,
                     KEY_QUERY_VALUE, NULL, &wine_ports_key, NULL );

    /* add user-defined serial ports */
    memset(used, 0, sizeof(used));
    for (i = 0; ; i++)
    {
        port_len = ARRAY_SIZE(port);
        size = sizeof(reg_value);
        if (RegEnumValueW( wine_ports_key, i, port, &port_len, NULL,
                    &type, (BYTE*)reg_value, &size ) != ERROR_SUCCESS)
            break;
        if (type != REG_SZ || wcsnicmp( port, port_prefix, 3 ))
            continue;

        n = wcstol( port + 3, NULL, 10 );
        if (n < 1 || n >= MAX_PORTS)
            continue;

        if (!WideCharToMultiByte( CP_UNIXCP, WC_ERR_INVALID_CHARS, reg_value, size/sizeof(WCHAR),
                    unix_path, sizeof(unix_path), NULL, NULL))
            continue;

        used[n - 1] = TRUE;
        sprintf( dosdev, dosdev_fmt, n );
        create_port_device( driver, n, unix_path, dosdev, &windows_ports_key );
    }

    /* look for ports in the usual places */

    for (n = 1; *devices; n++, devices += strlen(devices) + 1)
    {
        while (n <= MAX_PORTS && used[n - 1]) n++;
        if (n > MAX_PORTS) break;
        sprintf( dosdev, dosdev_fmt, n );
        create_port_device( driver, n, devices, dosdev, &windows_ports_key );
    }

    RegCloseKey( wine_ports_key );
    RegCloseKey( windows_ports_key );
}

/* driver entry point for the serial port driver */
NTSTATUS WINAPI serial_driver_entry( DRIVER_OBJECT *driver, UNICODE_STRING *path )
{
    char devices[4096];
    struct detect_ports_params params = { devices, sizeof(devices) };

    serial_driver = driver;
    /* TODO: fill in driver->MajorFunction */

    MOUNTMGR_CALL( detect_serial_ports, &params );
    create_port_devices( driver, devices );

    return STATUS_SUCCESS;
}

/* driver entry point for the parallel port driver */
NTSTATUS WINAPI parallel_driver_entry( DRIVER_OBJECT *driver, UNICODE_STRING *path )
{
    char devices[4096];
    struct detect_ports_params params = { devices, sizeof(devices) };

    parallel_driver = driver;
    /* TODO: fill in driver->MajorFunction */

    MOUNTMGR_CALL( detect_parallel_ports, &params );
    create_port_devices( driver, devices );

    return STATUS_SUCCESS;
}
