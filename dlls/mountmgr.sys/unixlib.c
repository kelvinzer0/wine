/*
 * MountMgr Unix interface
 *
 * Copyright 2021 Alexandre Julliard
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <string.h>
#ifdef __linux__
#include <linux/fs.h>
#endif
#ifdef HAVE_SCSI_SG_H
#include <scsi/sg.h>
#endif
#include <sys/stat.h>
#include <spawn.h>
#include <sys/wait.h>
#ifdef HAVE_SYS_STATFS_H
#include <sys/statfs.h>
#endif
#ifdef HAVE_SYS_STATVFS_H
# include <sys/statvfs.h>
#endif
#ifdef MAJOR_IN_MKDEV
#include <sys/mkdev.h>
#elif defined(MAJOR_IN_SYSMACROS)
#include <sys/sysmacros.h>
#endif
#ifdef HAVE_LINUX_MAJOR_H
# include <linux/major.h>
#endif
#ifdef __APPLE__
# include <CoreFoundation/CoreFoundation.h>
# include <sys/param.h>
#endif
#include <unistd.h>

#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(mountmgr);

static struct run_loop_params run_loop_params;

NTSTATUS errno_to_status( int err )
{
    TRACE( "errno = %d\n", err );
    switch (err)
    {
    case EAGAIN:    return STATUS_SHARING_VIOLATION;
    case EBADF:     return STATUS_INVALID_HANDLE;
    case EBUSY:     return STATUS_DEVICE_BUSY;
    case ENOSPC:    return STATUS_DISK_FULL;
    case EPERM:
    case EROFS:
    case EACCES:    return STATUS_ACCESS_DENIED;
    case ENOTDIR:   return STATUS_OBJECT_PATH_NOT_FOUND;
    case ENOENT:    return STATUS_OBJECT_NAME_NOT_FOUND;
    case EISDIR:    return STATUS_INVALID_DEVICE_REQUEST;
    case EMFILE:
    case ENFILE:    return STATUS_TOO_MANY_OPENED_FILES;
    case EINVAL:    return STATUS_INVALID_PARAMETER;
    case ENOTEMPTY: return STATUS_DIRECTORY_NOT_EMPTY;
    case EPIPE:     return STATUS_PIPE_DISCONNECTED;
    case EIO:       return STATUS_DEVICE_NOT_READY;
#ifdef ENOMEDIUM
    case ENOMEDIUM: return STATUS_NO_MEDIA_IN_DEVICE;
#endif
    case ENXIO:     return STATUS_NO_SUCH_DEVICE;
    case ENOTTY:
    case EOPNOTSUPP:return STATUS_NOT_SUPPORTED;
    case ECONNRESET:return STATUS_PIPE_DISCONNECTED;
    case EFAULT:    return STATUS_ACCESS_VIOLATION;
    case ESPIPE:    return STATUS_ILLEGAL_FUNCTION;
    case ELOOP:     return STATUS_REPARSE_POINT_NOT_RESOLVED;
#ifdef ETIME /* Missing on FreeBSD */
    case ETIME:     return STATUS_IO_TIMEOUT;
#endif
    case ENOEXEC:   /* ?? */
    case EEXIST:    /* ?? */
    default:
        FIXME( "Converting errno %d to STATUS_UNSUCCESSFUL\n", err );
        return STATUS_UNSUCCESSFUL;
    }
}

static char *get_dosdevices_path( const char *dev )
{
    const char *prefix = getenv( "WINEPREFIX" );
    char *path = NULL;

    if (prefix)
        asprintf( &path, "%s/dosdevices/%s", prefix, dev );
    else
        asprintf( &path, "%s/.wine/dosdevices/%s", getenv( "HOME" ), dev );

    return path;
}

static BOOL is_valid_device( struct stat *st )
{
#if defined(linux) || defined(__sun__)
    return S_ISBLK( st->st_mode );
#else
    /* disks are char devices on *BSD */
    return S_ISCHR( st->st_mode );
#endif
}

static void detect_devices( const char **paths, char *names, ULONG size )
{
    while (*paths)
    {
        char unix_path[32];
        unsigned int i = 0;

        for (;;)
        {
            int len = snprintf( unix_path, sizeof(unix_path), *paths, i++ );
            if (len + 2 > size) break;
            if (access( unix_path, F_OK ) != 0) break;
            strcpy( names, unix_path );
            names += len + 1;
            size -= len + 1;
        }
        paths++;
    }
    *names = 0;
}

void queue_device_op( enum device_op op, const char *udi, const char *device,
                      const char *mount_point, enum device_type type, const GUID *guid,
                      const char *serial, const char *label, const struct scsi_info *scsi_info )
{
    struct device_info *info;
    char *str, *end;

    info = calloc( 1, sizeof(*info) );
    str = info->str_buffer;
    end = info->str_buffer + sizeof(info->str_buffer);
    info->op = op;
    info->type = type;
#define ADD_STR(s) if (s && str + strlen(s) + 1 <= end) \
    { \
        info->s = strcpy( str, s ); \
        str += strlen(str) + 1; \
    }
    ADD_STR(udi);
    ADD_STR(device);
    ADD_STR(mount_point);
    ADD_STR(serial);
    ADD_STR(label);
#undef ADD_STR
    if (guid)
    {
        info->guid_buffer = *guid;
        info->guid = &info->guid_buffer;
    }
    if (scsi_info)
    {
        info->scsi_buffer = *scsi_info;
        info->scsi_info = &info->scsi_buffer;
    }
    NtQueueApcThread( run_loop_params.op_thread, run_loop_params.op_apc, (ULONG_PTR)info, 0, 0 );
}

static NTSTATUS run_loop( void *args )
{
    const struct run_loop_params *params = args;

    run_loop_params = *params;
    run_diskarbitration_loop();
    run_dbus_loop();
    return STATUS_SUCCESS;
}

static NTSTATUS dequeue_device_op( void *args )
{
    const struct dequeue_device_op_params *params = args;
    struct device_info *src = (struct device_info *)params->arg;
    struct device_info *dst = params->info;

    /* copy info to client address space and fix up pointers */
    *dst = *src;
    if (dst->udi) dst->udi = (char *)dst + (src->udi - (char *)src);
    if (dst->device) dst->device = (char *)dst + (src->device - (char *)src);
    if (dst->mount_point) dst->mount_point = (char *)dst + (src->mount_point - (char *)src);
    if (dst->serial) dst->serial = (char *)dst + (src->serial - (char *)src);
    if (dst->label) dst->label = (char *)dst + (src->label - (char *)src);
    if (dst->guid) dst->guid = &dst->guid_buffer;
    if (dst->scsi_info) dst->scsi_info = &dst->scsi_buffer;

    free( src );
    return STATUS_SUCCESS;
}

/* find or create a DOS drive for the corresponding Unix device */
static NTSTATUS add_drive( void *args )
{
    const struct add_drive_params *params = args;
    char *path, *p;
    char in_use[26];
    struct stat dev_st, drive_st;
    int drive, first, last, avail = 0;

    if (stat( params->device, &dev_st ) == -1 || !is_valid_device( &dev_st )) return STATUS_NO_SUCH_DEVICE;

    if (!(path = get_dosdevices_path( "a::" ))) return STATUS_NO_MEMORY;
    p = path + strlen(path) - 3;

    memset( in_use, 0, sizeof(in_use) );

    switch (params->type)
    {
    case DEVICE_FLOPPY:
        first = 0;
        last = 2;
        break;
    case DEVICE_CDROM:
    case DEVICE_DVD:
        first = 3;
        last = 26;
        break;
    default:
        first = 2;
        last = 26;
        break;
    }

    while (avail != -1)
    {
        avail = -1;
        for (drive = first; drive < last; drive++)
        {
            if (in_use[drive]) continue;  /* already checked */
            *p = 'a' + drive;
            if (stat( path, &drive_st ) == -1)
            {
                if (lstat( path, &drive_st ) == -1 && errno == ENOENT)  /* this is a candidate */
                {
                    if (avail == -1)
                    {
                        p[2] = 0;
                        /* if mount point symlink doesn't exist either, it's available */
                        if (lstat( path, &drive_st ) == -1 && errno == ENOENT) avail = drive;
                        p[2] = ':';
                    }
                }
                else in_use[drive] = 1;
            }
            else
            {
                in_use[drive] = 1;
                if (!is_valid_device( &drive_st )) continue;
                if (dev_st.st_rdev == drive_st.st_rdev) goto done;
            }
        }
        if (avail != -1)
        {
            /* try to use the one we found */
            drive = avail;
            *p = 'a' + drive;
            if (symlink( params->device, path ) != -1) goto done;
            /* failed, retry the search */
        }
    }
    free( path );
    return STATUS_OBJECT_NAME_COLLISION;

done:
    free( path );
    *params->letter = drive;
    return STATUS_SUCCESS;
}

static NTSTATUS get_dosdev_symlink( void *args )
{
    const struct get_dosdev_symlink_params *params = args;
    char *path;
    int ret;

    if (!(path = get_dosdevices_path( params->dev ))) return STATUS_NO_MEMORY;

    ret = readlink( path, params->dest, params->size );
    free( path );
    if (ret == -1) return STATUS_NO_SUCH_DEVICE;
    if (ret == params->size) return STATUS_BUFFER_TOO_SMALL;
    params->dest[ret] = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS set_dosdev_symlink( void *args )
{
    const struct set_dosdev_symlink_params *params = args;
    char *path;
    NTSTATUS status = STATUS_SUCCESS;

    if (!(path = get_dosdevices_path( params->dev ))) return STATUS_NO_MEMORY;

    if (params->dest && params->dest[0])
    {
        unlink( path );
        if (symlink( params->dest, path ) == -1) status = STATUS_ACCESS_DENIED;
    }
    else unlink( path );

    free( path );
    return status;
}

#ifdef __APPLE__
static LONGLONG get_free_bytes_for_important_data(int fd)
{
    CFURLRef url = NULL;
    CFNumberRef num = NULL;
    char *path = NULL;
    LONGLONG space = -1;

    if (!(path = malloc( MAXPATHLEN ))) goto done;
    if (fcntl( fd, F_GETPATH, path ) == -1) goto done;
    if (!(url = CFURLCreateFromFileSystemRepresentation( NULL, (UInt8 *)path, strlen( path ), false ))) goto done;
    if (!CFURLCopyResourcePropertyForKey( url, kCFURLVolumeAvailableCapacityForImportantUsageKey, &num, NULL )) goto done;
    CFNumberGetValue( num, kCFNumberLongLongType, &space );
    if (space == 0)
    {
        /* It's unlikely that a writeable disk has exactly 0 free bytes. This
         * probably means the disk is read-only, or is not APFS. Fall back to
         * statfs. */
        space = -1;
    }

done:
    free( path );
    if (url) CFRelease( url );
    if (num) CFRelease( num );
    return space;
}
#endif

static NTSTATUS get_volume_size_info( void *args )
{
    const struct get_volume_size_info_params *params = args;
    const char *unix_mount = params->unix_mount;
    struct size_info *info = params->info;

    struct stat st;
    ULONGLONG bsize;
    NTSTATUS status;
    int fd = -1;

#if !defined(linux) || !defined(HAVE_FSTATFS)
    struct statvfs stfs;
#else
    struct statfs stfs;
#endif

#ifdef __APPLE__
    LONGLONG important_free_bytes;
#endif

    if (!unix_mount) return STATUS_NO_SUCH_DEVICE;

    if (unix_mount[0] != '/')
    {
        char *path = get_dosdevices_path( unix_mount );
        if (path) fd = open( path, O_RDONLY );
        free( path );
    }
    else fd = open( unix_mount, O_RDONLY );

    if (fstat( fd, &st ) < 0)
    {
        status = errno_to_status( errno );
        goto done;
    }
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))
    {
        status = STATUS_INVALID_DEVICE_REQUEST;
        goto done;
    }

    /* Linux's fstatvfs is buggy */
#if !defined(linux) || !defined(HAVE_FSTATFS)
    if (fstatvfs( fd, &stfs ) < 0)
    {
        status = errno_to_status( errno );
        goto done;
    }
    bsize = stfs.f_frsize;
#else
    if (fstatfs( fd, &stfs ) < 0)
    {
        status = errno_to_status( errno );
        goto done;
    }
    bsize = stfs.f_bsize;
#endif

#ifdef __APPLE__
    important_free_bytes = get_free_bytes_for_important_data( fd );
    if (important_free_bytes != -1) stfs.f_bavail = stfs.f_bfree = important_free_bytes / bsize;
#endif

    if (bsize == 2048)  /* assume CD-ROM */
    {
        info->bytes_per_sector = 2048;
        info->sectors_per_allocation_unit = 1;
    }
    else
    {
        info->bytes_per_sector = 512;
        info->sectors_per_allocation_unit = 8;
    }

    info->total_allocation_units =
        bsize * stfs.f_blocks / (info->bytes_per_sector * info->sectors_per_allocation_unit);
    info->caller_available_allocation_units =
        bsize * stfs.f_bavail / (info->bytes_per_sector * info->sectors_per_allocation_unit);
    info->actual_available_allocation_units =
        bsize * stfs.f_bfree / (info->bytes_per_sector * info->sectors_per_allocation_unit);

    status = STATUS_SUCCESS;

done:
    close( fd );
    return status;
}

static NTSTATUS get_volume_dos_devices( void *args )
{
    const struct get_volume_dos_devices_params *params = args;
    struct stat dev_st, drive_st;
    char *path;
    int i;

    if (stat( params->mount_point, &dev_st ) == -1) return STATUS_NO_SUCH_DEVICE;
    if (!(path = get_dosdevices_path( "a:" ))) return STATUS_NO_MEMORY;

    *params->dosdev = 0;
    for (i = 0; i < 26; i++)
    {
        path[strlen(path) - 2] = 'a' + i;
        if (stat( path, &drive_st ) != -1 && drive_st.st_rdev == dev_st.st_rdev) *params->dosdev |= 1 << i;
    }
    free( path );
    return STATUS_SUCCESS;
}

static NTSTATUS read_volume_file( void *args )
{
    const struct read_volume_file_params *params = args;
    int ret, fd = -1;
    char *name = NULL;

    asprintf( &name, "%s/%s", params->volume, params->file );

    if (name[0] != '/')
    {
        char *path = get_dosdevices_path( name );
        if (path) fd = open( path, O_RDONLY );
        free( path );
    }
    else fd = open( name, O_RDONLY );

    free( name );
    if (fd == -1) return STATUS_NO_SUCH_FILE;
    ret = read( fd, params->buffer, *params->size );
    close( fd );
    if (ret == -1) return STATUS_NO_SUCH_FILE;
    *params->size = ret;
    return STATUS_SUCCESS;
}

static NTSTATUS match_unixdev( void *args )
{
    const struct match_unixdev_params *params = args;
    struct stat st;

    return !stat( params->device, &st ) && st.st_rdev == params->unix_dev;
}

static NTSTATUS check_device_access( void *args )
{
#ifdef __APPLE__
    const char *unix_device = args;
    if (access( unix_device, R_OK )) return STATUS_ACCESS_DENIED;
#endif
    return STATUS_SUCCESS;
}

static NTSTATUS dismount( void *args )
{
    const struct dismount_params *params = args;
    NTSTATUS status;
    int fd;

    if ((fd = open( params->unix_device, O_RDONLY )) < 0)
        return errno_to_status( errno );

    status = ntdll_unmount_device( fd, params->unix_mount );

    close( fd );
    if (!status && params->unix_mount && !strncmp( params->unix_mount, "/run/wine-mnt/", 14 ))
        rmdir( params->unix_mount );
    return status;
}

static NTSTATUS detect_serial_ports( void *args )
{
    const struct detect_ports_params *params = args;
    static const char *paths[] =
    {
#ifdef linux
        "/dev/ttyS%u",
        "/dev/ttyUSB%u",
        "/dev/ttyACM%u",
#elif defined(__FreeBSD__) || defined(__FreeBSD_kernel__)
        "/dev/cuau%u",
#elif defined(__DragonFly__)
        "/dev/cuaa%u",
#endif
        NULL
    };

    detect_devices( paths, params->names, params->size );
    return STATUS_SUCCESS;
}

static NTSTATUS detect_parallel_ports( void *args )
{
    const struct detect_ports_params *params = args;
    static const char *paths[] =
    {
#ifdef linux
        "/dev/lp%u",
#endif
        NULL
    };

    detect_devices( paths, params->names, params->size );
    return STATUS_SUCCESS;
}

static NTSTATUS set_shell_folder( void *args )
{
    const struct set_shell_folder_params *params = args;
    const char *link = params->link;
    struct stat st;
    const char *home;
    char *folder = NULL, *backup = NULL, *homelink = NULL;
    NTSTATUS status = STATUS_SUCCESS;

    if (link && (!strcmp( link, "$HOME" ) || !strncmp( link, "$HOME/", 6 )) && (home = getenv( "HOME" )))
    {
        link += 5;
        asprintf( &homelink, "%s%s", home, link );
        link = homelink;
    }

    /* ignore nonexistent link targets */
    if (link && (stat( link, &st ) || !S_ISDIR( st.st_mode )))
    {
        status = STATUS_OBJECT_NAME_NOT_FOUND;
        goto done;
    }

    status = ntdll_get_unix_file_name( params->folder, &folder, FILE_OPEN_IF );
    if (status == STATUS_NO_SUCH_FILE) status = STATUS_SUCCESS;
    if (status) goto done;

    if (params->create_backup) asprintf( &backup, "%s.backup", folder );

    if (!lstat( folder, &st )) /* move old folder/link out of the way */
    {
        if (S_ISLNK( st.st_mode ))
        {
            unlink( folder );
        }
        else if (link && S_ISDIR( st.st_mode ))
        {
            if (rmdir( folder ))  /* non-empty dir, try to make a backup */
            {
                if (!backup || rename( folder, backup ))
                {
                    status = STATUS_OBJECT_NAME_COLLISION;
                    goto done;
                }
            }
        }
        else goto done; /* nothing to do, folder already exists */
    }

    if (link) symlink( link, folder );
    else
    {
        if (backup && !lstat( backup, &st ) && S_ISDIR( st.st_mode )) rename( backup, folder );
        else mkdir( folder, 0777 );
    }

done:
    free( backup );
    free( folder );
    free( homelink );
    return status;
}

static NTSTATUS get_shell_folder( void *args )
{
    const struct get_shell_folder_params *params = args;
    char *folder = NULL;
    NTSTATUS status = ntdll_get_unix_file_name( params->folder, &folder, FILE_OPEN );

    if (!status)
    {
        int ret = readlink( folder, params->buffer, params->size - 1 );
        free( folder );
        if (ret < 0) return STATUS_OBJECT_NAME_NOT_FOUND;
        params->buffer[ret] = 0;
    }
    return status;
}

static unsigned int pass_rd32( const unsigned char *p )
{
    unsigned int v;
    memcpy( &v, p, sizeof(v) );
    return v;
}

static void pass_wr32( unsigned char *p, unsigned int v )
{
    memcpy( p, &v, sizeof(v) );
}

/* Forward IOCTL_ATA_PASS_THROUGH(_DIRECT) and IOCTL_SCSI_PASS_THROUGH for
 * disk devices to the Linux SG_IO interface. */
static NTSTATUS disk_pass_through( void *args )
{
    struct disk_pass_params *params = args;
    const unsigned char *in = params->input;
    unsigned char *base = params->output;
    NTSTATUS status = STATUS_NOT_SUPPORTED;
    int fd;

    params->ret_size = 0;
    if (!params->unix_device || !in || !base) return STATUS_INVALID_PARAMETER;

    /* Keep the device open between ioctls: repeatedly closing/reopening it
     * can reset the controller's download-stream state between the header,
     * payload and jump transfers of a multi-transfer download. */
    {
        static int cached_fd = -1;
        static char cached_path[256];

        if (cached_fd < 0 || strcmp( cached_path, params->unix_device ))
        {
            if (cached_fd >= 0) close( cached_fd );
            cached_fd = open( params->unix_device, O_RDWR );
            if (cached_fd < 0) cached_fd = open( params->unix_device, O_RDONLY );
            if (cached_fd < 0) return errno_to_status( errno );
            {
                size_t len = strlen( params->unix_device );
                if (len >= sizeof(cached_path)) len = sizeof(cached_path) - 1;
                memcpy( cached_path, params->unix_device, len );
                cached_path[len] = 0;
            }
        }
        fd = cached_fd;
    }

#ifdef HAVE_SCSI_SG_H
    if (params->code == IOCTL_SCSI_PASS_THROUGH)
    {
        sg_io_hdr_t cmd;
        unsigned char cdb[16];
        unsigned int cdb_len, sense_len, data_in, dlen, timeout, buf_off, sense_off, cdb_off;

        if (params->wow64)
        {
            if (params->input_size < 44) goto done;
            cdb_len = in[6]; sense_len = in[7]; data_in = in[8];
            dlen = pass_rd32( in + 12 ); timeout = pass_rd32( in + 16 );
            buf_off = pass_rd32( in + 20 ); sense_off = pass_rd32( in + 24 ); cdb_off = 28;
        }
        else
        {
            if (params->input_size < 52) goto done;
            cdb_len = in[6]; sense_len = in[7]; data_in = in[8];
            dlen = pass_rd32( in + 12 ); timeout = pass_rd32( in + 16 );
            memcpy( &buf_off, in + 24, sizeof(buf_off) < 8 ? sizeof(buf_off) : 4 );
            {
                unsigned long long v = 0;
                memcpy( &v, in + 24, 8 );
                buf_off = (unsigned int)v;
            }
            sense_off = pass_rd32( in + 32 ); cdb_off = 36;
        }
        if (cdb_len > 16) goto done;
        if (sense_len > 64) sense_len = 64;
        if (dlen > 0 && buf_off < cdb_off + 16) goto done;
        memcpy( cdb, in + cdb_off, cdb_len );

        memset( &cmd, 0, sizeof(cmd) );
        cmd.interface_id = 'S';
        cmd.dxfer_len = dlen;
        cmd.cmd_len = cdb_len;
        cmd.cmdp = cdb;
        cmd.mx_sb_len = sense_len;
        cmd.timeout = timeout ? timeout * 1000 : 10000;
        if (sense_len) cmd.sbp = base + sense_off;

        switch (data_in)
        {
        case 1: /* SCSI_IOCTL_DATA_IN */
            cmd.dxfer_direction = SG_DXFER_FROM_DEV;
            cmd.dxferp = base + buf_off;
            break;
        case 0: /* SCSI_IOCTL_DATA_OUT */
            cmd.dxfer_direction = SG_DXFER_TO_DEV;
            cmd.dxferp = (void *)(base + buf_off);
            break;
        case 2: /* SCSI_IOCTL_DATA_UNSPECIFIED */
            cmd.dxfer_direction = SG_DXFER_NONE;
            break;
        default:
            goto done;
        }
        if (ioctl( fd, SG_IO, &cmd )) { status = errno_to_status( errno ); goto done; }
        base[2] = cmd.status;
        pass_wr32( base + 12, dlen - cmd.resid );
        base[7] = (unsigned char)cmd.sb_len_wr;
        params->ret_size = params->output_size;
        status = STATUS_SUCCESS;
    }
    else if (params->code == IOCTL_ATA_PASS_THROUGH ||
             params->code == IOCTL_ATA_PASS_THROUGH_DIRECT)
    {
        sg_io_hdr_t cmd;
        unsigned char cdb[16];
        unsigned char sense[64];
        const unsigned char *curr, *prev;
        unsigned char *prev_out;
        unsigned int flags, dlen, timeout, ptr_off, prev_off, curr_off, hdr_size;
        unsigned int is_direct = (params->code == IOCTL_ATA_PASS_THROUGH_DIRECT);
        unsigned int to_dev, proto, tlen, extend;
        unsigned char opcode;
        void *data_ptr;

        if (params->wow64)
        {
            ptr_off = 16; prev_off = 20; curr_off = 28; hdr_size = 36;
        }
        else if (is_direct)
        {
            ptr_off = 24; prev_off = 32; curr_off = 40; hdr_size = 48;
        }
        else
        {
            ptr_off = 16; prev_off = 20; curr_off = 28; hdr_size = 36;
        }
        if (params->input_size < hdr_size) goto done;
        flags = in[2] | (in[3] << 8);
        dlen = pass_rd32( in + 8 );
        timeout = pass_rd32( in + 12 );
        curr = in + curr_off;
        prev = in + prev_off;
        prev_out = base + prev_off;
        opcode = curr[6];

        if (is_direct)
        {
            if (params->wow64)
                data_ptr = (void *)(ULONG_PTR)pass_rd32( in + ptr_off );
            else
            {
                unsigned long long v = 0;
                memcpy( &v, in + ptr_off, 8 );
                data_ptr = (void *)(ULONG_PTR)v;
            }
        }
        else
            data_ptr = base + pass_rd32( in + ptr_off );

        to_dev = (flags & 4) != 0; /* ATA_FLAGS_DATA_OUT; DATA_IN is bit 1 */
        if (!dlen) proto = 3; /* non-data */
        else if (to_dev) proto = (opcode == 0x35 || opcode == 0xCA) ? 11 : 5;
        else proto = (opcode == 0x25 || opcode == 0xC8) ? 10 : 4;
        tlen = dlen == 512 ? 1 : dlen == 1024 ? 2 : dlen ? 3 : 0;
        extend = prev[0] | prev[1] | prev[2] | prev[3] | prev[4];

        memset( cdb, 0, sizeof(cdb) );
        if (extend)
        {
            /* ATA PASS-THROUGH (16): opcode 0x85 */
            cdb[0] = 0x85;
            cdb[1] = (proto << 1) | 1;
            cdb[2] = tlen;
            cdb[3] = prev[0]; cdb[4] = curr[0];
            cdb[5] = prev[1]; cdb[6] = curr[1];
            cdb[7] = prev[2]; cdb[8] = curr[2];
            cdb[9] = prev[3]; cdb[10] = curr[3];
            cdb[11] = prev[4]; cdb[12] = curr[4];
            cdb[13] = curr[5]; cdb[14] = curr[6];
            cdb[15] = 0x02; /* CK_COND */
        }
        else
        {
            /* ATA PASS-THROUGH (12): opcode 0xA1 */
            cdb[0] = 0xA1;
            cdb[1] = (proto << 1) | 1;
            cdb[2] = tlen;
            cdb[3] = curr[0]; cdb[4] = curr[1];
            cdb[5] = curr[2]; cdb[6] = curr[3]; cdb[7] = curr[4];
            cdb[8] = curr[5]; cdb[9] = curr[6];
            cdb[11] = 0x02; /* CK_COND */
        }

        memset( &cmd, 0, sizeof(cmd) );
        cmd.interface_id = 'S';
        cmd.dxfer_len = dlen;
        cmd.cmd_len = extend ? 16 : 12;
        cmd.cmdp = cdb;
        cmd.mx_sb_len = sizeof(sense);
        cmd.sbp = sense;
        cmd.timeout = timeout ? timeout * 1000 : 10000;
        cmd.dxfer_direction = !dlen ? SG_DXFER_NONE : to_dev ? SG_DXFER_TO_DEV : SG_DXFER_FROM_DEV;
        cmd.dxferp = data_ptr;

        if (ioctl( fd, SG_IO, &cmd )) { status = errno_to_status( errno ); goto done; }

        if (cmd.status != 0 && cmd.sb_len_wr >= 22)
        {
            unsigned int off;
            for (off = 8; off + 1 < cmd.sb_len_wr; )
            {
                unsigned int dtype = sense[off];
                unsigned int dlen2 = sense[off + 1];
                if (dtype == 0x09 && dlen2 >= 12 && off + 14 <= cmd.sb_len_wr)
                {
                    /* ATA Status Return descriptor: +4 status, +5 error,
                     * +6..+12 taskfile regs (features,count,lbal,lbam,lbah,device) */
                    prev_out[0] = sense[off + 5];
                    prev_out[1] = sense[off + 7];
                    prev_out[2] = sense[off + 8];
                    prev_out[3] = sense[off + 9];
                    prev_out[4] = sense[off + 10];
                    prev_out[5] = sense[off + 11];
                    prev_out[6] = sense[off + 4];
                    break;
                }
                if (!dlen2) break;
                off += 2 + dlen2;
            }
        }
        params->ret_size = hdr_size + (!to_dev && dlen ? dlen : 0);
        if (params->ret_size > params->output_size) params->ret_size = params->output_size;
        status = STATUS_SUCCESS;
    }

done:
    /* fd stays cached open across ioctls (see above) */
#endif
    return status;
}

/* Forward SMART_RCV_DRIVE_DATA to the Linux SG_IO ATA pass-through
 * interface: the SENDCMDINPARAMS IDEREGS become an ATA PASS-THROUGH (16)
 * command with a one-sector PIO data-in transfer. */
static NTSTATUS smart_rcv_drive_data( void *args )
{
    struct smart_rcv_params *params = args;
    const unsigned char *in = params->input;
    unsigned char *out = params->output;
    NTSTATUS status;
    int fd;

    params->ret_size = 0;
    if (!params->unix_device || !in || !out) return STATUS_INVALID_PARAMETER;
    /* SENDCMDINPARAMS: cBufferSize at 0, IDEREGS at 4, bDriveNumber at 12 */
    if (params->input_size < 12 || params->output_size < 12) return STATUS_BUFFER_TOO_SMALL;

    fd = open( params->unix_device, O_RDWR | O_NONBLOCK );
    if (fd < 0) fd = open( params->unix_device, O_RDONLY | O_NONBLOCK );
    if (fd < 0) return errno_to_status( errno );

#ifdef HAVE_SCSI_SG_H
    {
        unsigned char data[512], sense[64], cdb[16];
        sg_io_hdr_t cmd;

        memset( cdb, 0, sizeof(cdb) );
        cdb[0] = 0x85;      /* ATA PASS-THROUGH (16) */
        cdb[1] = 4 << 1;    /* protocol: PIO data-in */
        cdb[2] = 0x01;      /* T_LENGTH: one sector */
        cdb[4] = in[4];     /* features */
        cdb[6] = in[5];     /* sector count */
        cdb[8] = in[6];     /* sector number */
        cdb[10] = in[7];    /* cylinder low */
        cdb[12] = in[8];    /* cylinder high */
        cdb[13] = in[9];    /* drive head */
        cdb[14] = in[10];   /* command */

        memset( &cmd, 0, sizeof(cmd) );
        cmd.interface_id = 'S';
        cmd.dxfer_direction = SG_DXFER_FROM_DEV;
        cmd.dxfer_len = sizeof(data);
        cmd.dxferp = data;
        cmd.cmd_len = sizeof(cdb);
        cmd.cmdp = cdb;
        cmd.sbp = sense;
        cmd.mx_sb_len = sizeof(sense);
        cmd.timeout = 10000;

        if (ioctl( fd, SG_IO, &cmd ))
            status = errno_to_status( errno );
        else
        {
            unsigned int len = params->output_size < 12 + sizeof(data) ?
                                params->output_size : 12 + sizeof(data);

            /* SENDCMDOUTPARAMS: cBufferSize, DRIVERSTATUS, then SMART data */
            memset( out, 0, len );
            pass_wr32( out, sizeof(data) );
            out[4] = 0;          /* bDriverError: command completed */
            out[5] = cmd.status; /* bIDEStatus */
            memcpy( out + 12, data, len - 12 );
            params->ret_size = len;
            status = STATUS_SUCCESS;
        }
    }
#else
    status = STATUS_NOT_SUPPORTED;
#endif
    close( fd );
    return status;
}

static void read_sysfs_text( const char *path, char *buf, size_t size )
{
    int fd = open( path, O_RDONLY );
    ssize_t r;

    if (!size) return;
    buf[0] = 0;
    if (fd < 0) return;
    r = read( fd, buf, size - 1 );
    close( fd );
    if (r > 0)
    {
        buf[r] = 0;
        buf[strcspn( buf, "\n" )] = 0;
    }
}

/* Read raw sectors from a whole-disk unix device (for partition-table
 * parsing) and optionally report the whole-device size. */
static NTSTATUS disk_read( void *args )
{
    struct disk_read_params *params = args;
    unsigned char *buf = params->buffer;
    unsigned int done = 0;
    int fd;

    params->ret_size = 0;
    params->transport[0] = 0;
    params->removable = (unsigned int)-1;
    params->usb_vendor[0] = 0;
    params->usb_product[0] = 0;
    params->usb_vid = 0;
    params->usb_pid = 0;
    if (!params->unix_device) return STATUS_INVALID_PARAMETER;
    if (params->size && !buf) return STATUS_INVALID_PARAMETER;
    TRACE( "disk_read %s offset %llu size %u\n", params->unix_device,
           (unsigned long long)params->offset, params->size );

    /* sysfs transport/removable for block devices (helps callers report
     * the real bus type, e.g. USB sticks, instead of a generic SCSI). */
    {
        const char *base = strrchr( params->unix_device, '/' );
        char path[128];
        int n;

        base = base ? base + 1 : params->unix_device;
        n = snprintf( path, sizeof(path), "/sys/block/%s/device/transport", base );
        if (n > 0 && n < (int)sizeof(path))
        {
            int tfd = open( path, O_RDONLY );
            if (tfd >= 0)
            {
                ssize_t r = read( tfd, params->transport, sizeof(params->transport) - 1 );
                if (r > 0)
                {
                    params->transport[r] = 0;
                    params->transport[strcspn( params->transport, "\n" )] = 0;
                }
                close( tfd );
            }
        }
        n = snprintf( path, sizeof(path), "/sys/block/%s/removable", base );
        if (n > 0 && n < (int)sizeof(path))
        {
            int tfd = open( path, O_RDONLY );
            if (tfd >= 0)
            {
                char c = 0;
                if (read( tfd, &c, 1 ) == 1 && (c == '0' || c == '1'))
                    params->removable = (c == '1');
                close( tfd );
            }
        }
        /* USB vendor/product strings: walk up from the block device's
         * sysfs dir to the USB device dir (holds idVendor/manufacturer). */
        {
            char linkpath[128], resolved[512];
            int level;

            n = snprintf( linkpath, sizeof(linkpath), "/sys/block/%s/device", base );
            if (n > 0 && n < (int)sizeof(linkpath) &&
                realpath( linkpath, resolved ))
            {
                for (level = 0; level < 8; level++)
                {
                    char vidpath[560];
                    char *slash = strrchr( resolved, '/' );
                    const char *comp = slash ? slash + 1 : resolved;

                    /* ATA host dirs (ata1, ata2, ...) in the path mean
                     * a SATA-attached device; the per-device transport
                     * file does not exist for sd devices on this kernel. */
                    if (!params->transport[0] && comp[0] == 'a' && comp[1] == 't' &&
                        comp[2] == 'a' && comp[3] >= '0' && comp[3] <= '9')
                        strcpy( params->transport, "sata" );

                    n = snprintf( vidpath, sizeof(vidpath), "%s/idVendor", resolved );
                    if (n > 0 && n < (int)sizeof(vidpath) && access( vidpath, F_OK ) == 0)
                    {
                        char mpath[560], ppath[560], tmp[16];

                        snprintf( mpath, sizeof(mpath), "%s/manufacturer", resolved );
                        snprintf( ppath, sizeof(ppath), "%s/product", resolved );
                        read_sysfs_text( mpath, params->usb_vendor, sizeof(params->usb_vendor) );
                        read_sysfs_text( ppath, params->usb_product, sizeof(params->usb_product) );
                        read_sysfs_text( vidpath, tmp, sizeof(tmp) );
                        params->usb_vid = (unsigned short)strtoul( tmp, NULL, 16 );
                        snprintf( ppath, sizeof(ppath), "%s/idProduct", resolved );
                        read_sysfs_text( ppath, tmp, sizeof(tmp) );
                        params->usb_pid = (unsigned short)strtoul( tmp, NULL, 16 );
                        strcpy( params->transport, "usb" );
                        break;
                    }
                    if (!slash || slash == resolved) break;
                    *slash = 0;
                }
            }
        }
    }

    TRACE( "transport %s removable %u vid %04x pid %04x vendor %s product %s\n",
           params->transport, params->removable, params->usb_vid, params->usb_pid,
           params->usb_vendor, params->usb_product );
    fd = open( params->unix_device, O_RDONLY );
    if (fd < 0) return errno_to_status( errno );

    if (params->disk_size)
    {
        ULONGLONG size = 0;
#ifdef __linux__
        if (ioctl( fd, BLKGETSIZE64, &size ) < 0) size = 0;
#endif
        *params->disk_size = size;
    }

    while (done < params->size)
    {
        ssize_t n = pread( fd, buf + done, params->size - done, params->offset + done );
        if (n < 0)
        {
            if (errno == EINTR) continue;
            close( fd );
            return errno_to_status( errno );
        }
        if (!n) break;
        done += n;
    }
    close( fd );
    params->ret_size = done;
    return STATUS_SUCCESS;
}

/* Write raw sectors to a whole-disk unix device (partition-table
 * writes from DELETE/CREATE/SET_DRIVE_LAYOUT ioctls). */
static NTSTATUS disk_write( void *args )
{
    struct disk_write_params *params = args;
    const unsigned char *buf = params->buffer;
    unsigned int done = 0;
    int fd;

    params->ret_size = 0;
    TRACE( "disk_write %s offset %llu size %u buf %p\n",
           params->unix_device ? params->unix_device : "(null)",
           (unsigned long long)params->offset, params->size, buf );
    if (!params->unix_device || (params->size && !buf)) return STATUS_INVALID_PARAMETER;
    fd = open( params->unix_device, O_RDWR );
    if (fd < 0) return errno_to_status( errno );
    while (done < params->size)
    {
        ssize_t n = pwrite( fd, buf + done, params->size - done, params->offset + done );
        if (n < 0)
        {
            if (errno == EINTR) continue;
            close( fd );
            return errno_to_status( errno );
        }
        if (!n) { close( fd ); return STATUS_UNSUCCESSFUL; }
        done += n;
    }
    if (params->size && fsync( fd ) < 0)
    {
        NTSTATUS status = errno_to_status( errno );
        close( fd );
        return status;
    }
    close( fd );
    params->ret_size = done;
    return STATUS_SUCCESS;
}

/* Find the current mount point of a block device by scanning
 * /proc/mounts. This reflects mounts made after our last udisks
 * event (e.g. by fmifs or the desktop automounter in another
 * mount namespace), keeping volume->unix_mount truthful. */
static void unescape_mount_field( char *s )
{
    char *r = s, *w = s;

    while (*r)
    {
        if (r[0] == '\\' && r[1] >= '0' && r[1] <= '7' && r[2] >= '0' && r[2] <= '7' &&
            r[3] >= '0' && r[3] <= '7')
        {
            *w++ = (char)((r[1] - '0') << 6 | (r[2] - '0') << 3 | (r[3] - '0'));
            r += 4;
        }
        else *w++ = *r++;
    }
    *w = 0;
}

static NTSTATUS find_mount_point( const char *unix_device, char *out, size_t outlen )
{
    struct stat dev_st;
    FILE *f;
    char line[1024];
    dev_t want_rdev = 0;
    int have_rdev = 0;

    out[0] = 0;
    if (!unix_device) return STATUS_INVALID_PARAMETER;
    if (stat( unix_device, &dev_st )) return STATUS_NO_SUCH_DEVICE;
    want_rdev = dev_st.st_rdev;
    have_rdev = S_ISBLK( dev_st.st_mode );
    f = fopen( "/proc/mounts", "r" );
    if (!f) return STATUS_NOT_FOUND;
    while (fgets( line, sizeof(line), f ))
    {
        char src[256], mnt[512];
        struct stat st;

        if (sscanf( line, "%255s %511s", src, mnt ) != 2) continue;
        if (!strcmp( src, unix_device ) ||
            (have_rdev && !stat( src, &st ) && S_ISBLK( st.st_mode ) && st.st_rdev == want_rdev))
        {
            unescape_mount_field( mnt );
            snprintf( out, outlen, "%s", mnt );
            fclose( f );
            TRACE( "mount point for %s: %s\n", unix_device, mnt );
            return STATUS_SUCCESS;
        }
    }
    fclose( f );
    return STATUS_NOT_FOUND;
}

static NTSTATUS get_mount_point( void *args )
{
    struct get_mount_point_params *params = args;

    return find_mount_point( params->unix_device, params->mount_point, sizeof(params->mount_point) );
}

/* Mount a volume that the host has not mounted yet (e.g. a partition
 * freshly formatted by a Windows application) at /run/wine-mnt/<device>,
 * so a drive letter can serve file I/O for it. */
static NTSTATUS mount_volume( void *args )
{
    struct mount_volume_params *params = args;
    struct stat st;
    char dir[256], name[128], *p, *base;
    pid_t pid;
    int status;

    params->mount_point[0] = 0;
    if (!params->unix_device) return STATUS_INVALID_PARAMETER;
    if (!find_mount_point( params->unix_device, params->mount_point, sizeof(params->mount_point) ))
        return STATUS_SUCCESS;

    if (stat( params->unix_device, &st ) || !S_ISBLK( st.st_mode )) return STATUS_NO_SUCH_DEVICE;

    base = strrchr( params->unix_device, '/' );
    base = base ? base + 1 : (char *)params->unix_device;
    snprintf( name, sizeof(name), "%s", base );
    for (p = name; *p; p++)
        if (!isalnum( (unsigned char)*p ) && *p != '.' && *p != '_' && *p != '-') *p = '_';

    if (mkdir( "/run/wine-mnt", 0755 ) && errno != EEXIST) return errno_to_status( errno );
    snprintf( dir, sizeof(dir), "/run/wine-mnt/%s", name );
    if (mkdir( dir, 0755 ) && errno != EEXIST) return errno_to_status( errno );

    {
        char *const argv[] = { (char *)"mount", (char *)params->unix_device, dir, NULL };
        char *const envp[] = { NULL };

        if (posix_spawn( &pid, "/bin/mount", NULL, NULL, argv, envp ))
            return STATUS_ACCESS_DENIED;
    }
    while (waitpid( pid, &status, 0 ) < 0)
        if (errno != EINTR) return errno_to_status( errno );
    if (!WIFEXITED(status) || WEXITSTATUS(status))
    {
        rmdir( dir );
        return STATUS_ACCESS_DENIED;
    }
    snprintf( params->mount_point, sizeof(params->mount_point), "%s", dir );
    TRACE( "mounted %s at %s\n", params->unix_device, dir );
    return STATUS_SUCCESS;
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    run_loop,
    dequeue_device_op,
    add_drive,
    get_dosdev_symlink,
    set_dosdev_symlink,
    get_volume_size_info,
    get_volume_dos_devices,
    read_volume_file,
    match_unixdev,
    check_device_access,
    cdrom_open,
    cdrom_close,
    cdrom_read,
    cdrom_ioctl,
    dismount,
    detect_serial_ports,
    detect_parallel_ports,
    set_shell_folder,
    get_shell_folder,
    dhcp_request,
    query_symbol_file,
    read_credential,
    write_credential,
    delete_credential,
    enumerate_credentials,
    disk_pass_through,
    smart_rcv_drive_data,
    disk_read,
    disk_write,
    get_mount_point,
    mount_volume,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count );
