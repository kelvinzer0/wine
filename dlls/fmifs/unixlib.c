/*
 * fmifs Unix laboratory: format a partition by delegating to the host
 * mkfs tools (mkntfs / mkfs.fat / mkfs.exfat).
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

#if 0
#pragma makedep unix
#endif

#include "config.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <linux/fs.h>
#endif

#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(fmifs);

/* Sector size / device size ioctls (fallbacks if linux headers absent). */
#ifndef BLKSSZGET
#define BLKSSZGET _IO(0x12, 104)
#endif
#ifndef BLKRRPART
#define BLKRRPART _IO(0x12, 95)
#endif
#ifndef BLKGETSIZE64
#define BLKGETSIZE64 _IOR(0x12, 114, size_t)
#endif

static int is_block_device( const char *path )
{
    struct stat st;
    return path && !stat( path, &st ) && S_ISBLK( st.st_mode );
}

static uint64_t params_u64( unsigned int lo, unsigned int hi )
{
    return ((uint64_t)hi << 32) | lo;
}

/* Look up the source device mounted at (or above) a mount point, by
 * scanning /proc/mounts. Returns 1 on success. */
static int mounts_source_for( const char *mountpoint, char *out, size_t outsize )
{
    FILE *f = fopen( "/proc/mounts", "r" );
    char line[1024];
    size_t best_len = 0;
    int found = 0;

    if (!f) return 0;
    while (fgets( line, sizeof(line), f ))
    {
        char src[256], mnt[512];
        unsigned int dump, pass;

        if (sscanf( line, "%255s %511s %*s %*s %u %u", src, mnt, &dump, &pass ) != 4) continue;
        if (!strcmp( mnt, mountpoint ) ||
            (!strncmp( mountpoint, mnt, strlen(mnt) ) && mountpoint[strlen(mnt)] == '/'))
        {
            if (strlen(mnt) >= best_len)
            {
                best_len = strlen(mnt);
                snprintf( out, outsize, "%s", src );
                found = 1;
            }
        }
    }
    fclose( f );
    return found;
}

/* Best-effort unmount of anything mounted from this device. */
static void try_umount_device( const char *device )
{
    FILE *f = fopen( "/proc/mounts", "r" );
    char line[1024];

    if (!f) return;
    while (fgets( line, sizeof(line), f ))
    {
        char src[256], mnt[512];

        if (sscanf( line, "%255s %511s", src, mnt ) != 2) continue;
        if (!strcmp( src, device ))
        {
            TRACE( "fmifs: unmounting %s (mounted from %s)\n", mnt, src );
            umount2( mnt, 0 );
        }
    }
    fclose( f );
}

/* Resolve a drive letter through the Wine prefix dosdevices symlink,
 * e.g. dosdevices/g: -> /dev/sdc1. Returns 1 on success with a block
 * device path (unmounted source if the letter points at a mount). */
static int resolve_letter_device( char letter, char *out, size_t outsize )
{
    const char *prefix = getenv( "WINEPREFIX" );
    char linkpath[PATH_MAX], target[PATH_MAX];
    ssize_t len;

    if (!prefix || !letter) return 0;
    snprintf( linkpath, sizeof(linkpath), "%s/dosdevices/%c:",
              prefix, tolower( (unsigned char)letter ) );
    len = readlink( linkpath, target, sizeof(target) - 1 );
    if (len < 0) return 0;
    target[len] = 0;

    if (target[0] != '/') /* relative to dosdevices/ dir */
    {
        char resolved[PATH_MAX];
        snprintf( resolved, sizeof(resolved), "%s/dosdevices/%s", prefix, target );
        snprintf( target, sizeof(target), "%s", resolved );
    }
    if (is_block_device( target ))
    {
        snprintf( out, outsize, "%s", target );
        return 1;
    }
    /* Letter points at a mounted directory: use its backing device. */
    if (mounts_source_for( target, out, outsize ) && is_block_device( out ))
        return 1;
    return 0;
}

static void whole_disk_of_partition( const char *name, char *out, size_t outsize )
{
    size_t len = strlen( name );

    snprintf( out, outsize, "%s", name );
    if (strstr( name, "nvme") || strstr( name, "mmcblk"))
    {
        char *p = out + len;
        while (p > out && isdigit( (unsigned char)p[-1] )) p--;
        if (p > out && p[-1] == 'p') *--p = 0;
    }
    else
    {
        char *p = out + len;
        while (p > out && isdigit( (unsigned char)p[-1] )) *--p = 0;
    }
}

/* Check whether partition `part_name` (e.g. "sdc1") of the whole disk
 * starts at `offset` (and has `length` when nonzero), by parsing the
 * disk's MBR/GPT. Returns 1 on match. */
static int partition_matches( const char *whole_path, const char *part_name,
                              uint64_t offset, uint64_t length )
{
    unsigned char sectors[1024];
    char whole_name[128];
    const char *base = strrchr( whole_path, '/' );
    int fd, part_index = 0;
    ssize_t got;

    base = base ? base + 1 : whole_path;
    snprintf( whole_name, sizeof(whole_name), "%s", base );

    /* partition index: trailing digits after last letter/'p' */
    {
        const char *p = part_name + strlen(part_name);
        while (p > part_name && isdigit( (unsigned char)p[-1] )) p--;
        part_index = atoi( p );
        if (part_index <= 0) return 0;
    }

    fd = open( whole_path, O_RDONLY );
    if (fd < 0) return 0;
    got = pread( fd, sectors, sizeof(sectors), 0 );
    if (got < 512) { close( fd ); return 0; }

    if (!memcmp( sectors + 512, "EFI PART", 8 )) /* GPT */
    {
        unsigned char *hdr = sectors + 512;
        uint64_t entry_lba = *(uint64_t *)(hdr + 72);
        uint32_t num_entries = *(uint32_t *)(hdr + 80);
        uint32_t entry_size = *(uint32_t *)(hdr + 84);
        unsigned char *entries;
        int found = 0;
        uint32_t i;

        if (!entry_size) entry_size = 128;
        if (entry_size < 128 || entry_size > 4096 || num_entries > 1024) { close( fd ); return 0; }
        entries = malloc( (size_t)num_entries * entry_size );
        if (!entries) { close( fd ); return 0; }
        if (pread( fd, entries, (size_t)num_entries * entry_size,
                   (off_t)entry_lba * 512 ) == (ssize_t)((size_t)num_entries * entry_size))
        {
            for (i = 0; i < num_entries && !found; i++)
            {
                unsigned char *e = entries + (size_t)i * entry_size;
                uint64_t first = *(uint64_t *)(e + 32), last = *(uint64_t *)(e + 40);

                if (!first) continue;
                if (first * 512 == offset &&
                    (!length || (last - first + 1) * 512 == length))
                    found = 1;
            }
        }
        free( entries );
        close( fd );
        return found;
    }
    if (sectors[510] == 0x55 && sectors[511] == 0xAA) /* MBR */
    {
        unsigned char *e;
        uint32_t lba, count;
        int ok;

        close( fd );
        if (part_index > 4) return 0;
        e = sectors + 446 + (part_index - 1) * 16;
        lba = *(uint32_t *)(e + 8);
        count = *(uint32_t *)(e + 12);
        ok = ((uint64_t)lba * 512 == offset) && (!length || (uint64_t)count * 512 == length);
        return ok;
    }
    close( fd );
    return 0;
}

static int read_sysfs_serial( const char *whole_name, char *out, size_t outsize )
{
    char path[256];
    FILE *f;
    size_t n;

    snprintf( path, sizeof(path), "/sys/block/%s/device/serial", whole_name );
    f = fopen( path, "r" );
    if (!f) return 0;
    n = fread( out, 1, outsize - 1, f );
    fclose( f );
    if (!n) return 0;
    out[n] = 0;
    while (n && (out[n-1] == '\n' || out[n-1] == '\r' || out[n-1] == ' ')) out[--n] = 0;
    return n > 0;
}

/* Fallback resolver used when no drive letter is known: scan block
 * devices for the partition matching starting offset/length (and the
 * disk serial when supplied and readable). */
static int scan_for_partition( uint64_t offset, uint64_t length, const char *serial,
                               char *out, size_t outsize )
{
    DIR *dir = opendir( "/dev" );
    struct dirent *de;
    int found = 0;

    if (!dir) return 0;
    while (!found && (de = readdir( dir )))
    {
        char whole[128], whole_path[256], part_path[256], disk_serial[128];

        if (de->d_name[0] == '.') continue;
        if (strncmp( de->d_name, "sd", 2 ) && strncmp( de->d_name, "vd", 2 ) &&
            strncmp( de->d_name, "xvd", 3 ) && strncmp( de->d_name, "nvme", 4 ) &&
            strncmp( de->d_name, "mmcblk", 6 )) continue;
        snprintf( part_path, sizeof(part_path), "/dev/%s", de->d_name );
        if (!is_block_device( part_path )) continue;
        whole_disk_of_partition( de->d_name, whole, sizeof(whole) );
        if (!strcmp( whole, de->d_name )) continue; /* whole disk itself */
        snprintf( whole_path, sizeof(whole_path), "/dev/%s", whole );
        if (!partition_matches( whole_path, de->d_name, offset, length )) continue;
        if (serial && serial[0] && read_sysfs_serial( whole, disk_serial, sizeof(disk_serial) ) &&
            strcmp( disk_serial, serial )) continue;
        TRACE( "fmifs: matched partition %s at offset %llu\n", part_path,
               (unsigned long long)offset );
        snprintf( out, outsize, "%s", part_path );
        found = 1;
    }
    closedir( dir );
    return found;
}

static unsigned int get_sector_size( int fd )
{
    int sector = 512;

    if (!ioctl( fd, BLKSSZGET, &sector ) && sector >= 512 && (sector & (sector - 1)) == 0)
        return (unsigned int)sector;
    return 512;
}

/* Run the first executable found in candidates[] with argv; returns
 * 1 if it exited with status 0. */
static int run_program( const char *candidates[], const char *argv[] )
{
    pid_t pid = fork();
    int status;

    if (pid == 0)
    {
        int i;
        for (i = 0; candidates[i]; i++)
        {
            execv( candidates[i], (char *const *)argv );
            if (!strchr( candidates[i], '/' )) execvp( candidates[i], (char *const *)argv );
        }
        _exit( 127 );
    }
    if (pid < 0) return 0;
    while (waitpid( pid, &status, 0 ) < 0)
    {
        if (errno != EINTR) return 0;
    }
    return WIFEXITED( status ) && WEXITSTATUS( status ) == 0;
}

static void sanitize_fat_label( const char *in, char *out, size_t outsize )
{
    size_t o = 0, i;

    for (i = 0; in && in[i] && o < 11 && o + 1 < outsize; i++)
    {
        unsigned char c = (unsigned char)in[i];
        if (isalnum( c )) out[o++] = toupper( c );
        else if (c == ' ') out[o++] = ' ';
    }
    while (o && out[o-1] == ' ') o--;
    out[o] = 0;
}

/* Find the current mount point of a block device in /proc/mounts
 * (matching by source path or device rdev). */
static int find_mount_for_device( const char *device, char *out, size_t outsize )
{
    struct stat dev_st, st;
    FILE *f;
    char line[1024];
    dev_t want_rdev = 0;
    int have_rdev = 0;

    if (!stat( device, &dev_st ) && S_ISBLK( dev_st.st_mode ))
    {
        want_rdev = dev_st.st_rdev;
        have_rdev = 1;
    }
    f = fopen( "/proc/mounts", "r" );
    if (!f) return 0;
    while (fgets( line, sizeof(line), f ))
    {
        char src[256], mnt[512];

        if (sscanf( line, "%255s %511s", src, mnt ) != 2) continue;
        if (!strcmp( src, device ) ||
            (have_rdev && !stat( src, &st ) && S_ISBLK( st.st_mode ) && st.st_rdev == want_rdev))
        {
            snprintf( out, outsize, "%s", mnt );
            fclose( f );
            return 1;
        }
    }
    fclose( f );
    return 0;
}

/* Point any dosdevices letter symlink that referenced the block
 * device at the live mount point directory instead, so letter
 * paths resolve into the mounted filesystem. */
static void update_dosdevices_symlinks( const char *device, const char *mountpoint )
{
    const char *prefix = getenv( "WINEPREFIX" );
    char dirpath[PATH_MAX];
    DIR *dir;
    struct dirent *de;

    if (!prefix) return;
    snprintf( dirpath, sizeof(dirpath), "%s/dosdevices", prefix );
    dir = opendir( dirpath );
    if (!dir) return;
    while ((de = readdir( dir )))
    {
        char path[PATH_MAX], target[PATH_MAX];
        ssize_t len;

        if (strlen( de->d_name ) != 2 || de->d_name[1] != ':') continue;
        snprintf( path, sizeof(path), "%s/%s", dirpath, de->d_name );
        len = readlink( path, target, sizeof(target) - 1 );
        if (len < 0) continue;
        target[len] = 0;
        if (!strcmp( target, device ))
        {
            TRACE( "fmifs: dosdevices %s -> %s (was %s)\n", de->d_name, mountpoint, device );
            unlink( path );
            symlink( mountpoint, path );
        }
    }
    closedir( dir );
}

/* Wine caches volume labels from a .windows-label file at the
 * filesystem root. Write it (and let mountmgr re-read it on its
 * next refresh) so the new label shows up instead of NO_LABEL. */
static void write_windows_label( const char *mountpoint, const char *label )
{
    char path[PATH_MAX];
    int fd;

    if (!label || !label[0]) return;
    snprintf( path, sizeof(path), "%s/.windows-label", mountpoint );
    fd = open( path, O_WRONLY | O_CREAT | O_TRUNC, 0644 );
    if (fd < 0)
    {
        ERR( "fmifs: cannot write %s: %s\n", path, strerror( errno ) );
        return;
    }
    write( fd, label, strlen(label) );
    write( fd, "\n", 1 );
    close( fd );
}

/* Make sure the freshly formatted filesystem is mounted so that
 * subsequent file writes through Wine land in the real filesystem
 * (host kernel driver) instead of raw block offsets. Waits briefly
 * for the desktop automounter first; if nothing mounted it, mounts
 * it ourselves at $WINEPREFIX/.fmifs-mnt/<label>. */
static void ensure_mounted( const char *device, const char *fstype, const char *label )
{
    const char *prefix;
    char mountpoint[PATH_MAX], base[PATH_MAX], mp[PATH_MAX], safe[64];
    size_t i, o;
    int tries;

    for (tries = 0; tries < 30; tries++)
    {
        if (find_mount_for_device( device, mountpoint, sizeof(mountpoint) ))
        {
            TRACE( "fmifs: %s already mounted at %s\n", device, mountpoint );
            write_windows_label( mountpoint, label );
            update_dosdevices_symlinks( device, mountpoint );
            return;
        }
        usleep( 100000 );
    }
    prefix = getenv( "WINEPREFIX" );
    if (!prefix) return;
    o = 0;
    for (i = 0; label && label[i] && o < sizeof(safe) - 1; i++)
    {
        unsigned char c = (unsigned char)label[i];
        safe[o++] = isalnum( c ) || c == '-' || c == '_' || c == '.' ? (char)c : '_';
    }
    safe[o] = 0;
    if (!safe[0]) snprintf( safe, sizeof(safe), "VOLUME" );
    snprintf( base, sizeof(base), "%s/.fmifs-mnt", prefix );
    mkdir( base, 0755 );
    snprintf( mp, sizeof(mp), "%s/%s", base, safe );
    mkdir( mp, 0755 );
    if (mount( device, mp, fstype, 0, NULL ) == 0)
    {
        TRACE( "fmifs: mounted %s (%s) at %s\n", device, fstype, mp );
        write_windows_label( mp, label );
        update_dosdevices_symlinks( device, mp );
    }
    else
    {
        ERR( "fmifs: cannot mount %s as %s at %s: %s\n",
             device, fstype, mp, strerror( errno ) );
    }
}

/* Force kernel partition rescan on whole disks. After a layout
 * rewrite the kernel defers rescanning (and /dev/sdXN node
 * creation) while the physical drive handle is open, so the new
 * partition node may not exist yet when we try to resolve it. */
static void reread_all_partitions( void )
{
    DIR *dir = opendir( "/dev" );
    struct dirent *de;

    if (!dir) return;
    while ((de = readdir( dir )))
    {
        const char *n = de->d_name;
        size_t len = strlen( n );
        BOOL whole = FALSE;
        char path[256];
        int fd;

        if (((n[0] == 's' && n[1] == 'd') || (n[0] == 'v' && n[1] == 'd') ||
             (n[0] == 'x' && n[1] == 'v' && n[2] == 'd')) && len >= 3 &&
            isalpha( (unsigned char)n[len-1]) && (len == 3 || isalpha( (unsigned char)n[2] )))
            whole = TRUE;
        else if (!strncmp( n, "nvme", 4 ))
        {
            const char *p = n + len;

            while (p > n && isdigit( (unsigned char)p[-1] )) p--;
            whole = p > n && p[-1] == 'n'; /* nvmeXnY, not ...pN partitions */
        }
        else if (!strncmp( n, "mmcblk", 6 ))
        {
            const char *p = n + len;

            while (p > n && isdigit( (unsigned char)p[-1] )) p--;
            whole = p > n && p[-1] == 'k'; /* mmcblkN, not mmcblkNpN partitions */
        }
        if (!whole) continue;
        snprintf( path, sizeof(path), "/dev/%s", n );
        fd = open( path, O_RDONLY );
        if (fd >= 0)
        {
            if (ioctl( fd, BLKRRPART ) == 0)
                TRACE( "fmifs: reread partitions on %s\n", path );
            close( fd );
        }
    }
    closedir( dir );
}

static NTSTATUS format_volume( void *args )
{
    struct format_volume_params *params = args;
    char device[256] = "";
    char sector_str[32], cluster_str[32], spc_str[32];
    uint64_t offset = params_u64( params->starting_offset_lo, params->starting_offset_hi );
    uint64_t length = params_u64( params->extent_length_lo, params->extent_length_hi );
    unsigned int sector_size;
    int fd, is_ntfs, is_fat, is_exfat, fat_bits = 0;
    char fat_label[16];

    TRACE( "fmifs: format letter=%c fs=%s label=%s cluster=%u quick=%u "
           "disk=%u offset=%llu len=%llu serial=%s\n",
           params->drive_letter ? params->drive_letter : '?',
           params->filesystem, params->label, params->cluster_size,
           params->quick, params->disk_number,
           (unsigned long long)offset, (unsigned long long)length, params->serial );

    is_ntfs  = !strcasecmp( params->filesystem, "NTFS" );
    is_fat   = !strcasecmp( params->filesystem, "FAT" ) ||
               !strncasecmp( params->filesystem, "FAT12", 5 ) ||
               !strncasecmp( params->filesystem, "FAT16", 5 ) ||
               !strncasecmp( params->filesystem, "FAT32", 5 );
    is_exfat = !strcasecmp( params->filesystem, "exFAT" );
    if (!is_ntfs && !is_fat && !is_exfat)
    {
        ERR( "fmifs: unsupported filesystem '%s'\n", params->filesystem );
        return STATUS_NOT_SUPPORTED;
    }
    if (!strcasecmp( params->filesystem, "FAT12" )) fat_bits = 12;
    else if (!strcasecmp( params->filesystem, "FAT16" )) fat_bits = 16;
    else if (!strcasecmp( params->filesystem, "FAT32" )) fat_bits = 32;

    reread_all_partitions();
    usleep( 200000 );

    if (params->drive_letter && resolve_letter_device( params->drive_letter, device, sizeof(device) ))
        TRACE( "fmifs: letter %c -> %s\n", params->drive_letter, device );
    else if ((offset || length) && scan_for_partition( offset, length, params->serial, device, sizeof(device) ))
        TRACE( "fmifs: scanned device %s\n", device );
    else
    {
        ERR( "fmifs: could not resolve a block device to format\n" );
        return STATUS_INVALID_DEVICE_REQUEST;
    }

    try_umount_device( device );

    fd = open( device, O_RDWR );
    if (fd < 0)
    {
        ERR( "fmifs: cannot open %s: %s\n", device, strerror( errno ) );
        return STATUS_ACCESS_DENIED;
    }
    sector_size = get_sector_size( fd );
    close( fd );

    snprintf( sector_str, sizeof(sector_str), "%u", sector_size );
    snprintf( cluster_str, sizeof(cluster_str), "%u", params->cluster_size );

    if (is_ntfs)
    {
        static const char *candidates[] = { "/usr/bin/mkntfs", "/sbin/mkntfs",
                                            "/usr/sbin/mkntfs", "mkntfs", NULL };
        const char *argv[16];
        int i = 0;

        argv[i++] = "mkntfs";
        argv[i++] = "-F";
        argv[i++] = params->quick ? "-Q" : "-f";
        argv[i++] = "-s"; argv[i++] = sector_str;
        if (params->cluster_size) { argv[i++] = "-c"; argv[i++] = cluster_str; }
        if (params->label[0]) { argv[i++] = "-L"; argv[i++] = params->label; }
        argv[i++] = device;
        argv[i] = NULL;
        if (run_program( candidates, argv )) { ensure_mounted( device, "ntfs3", params->label ); return STATUS_SUCCESS; }
        ERR( "fmifs: mkntfs failed on %s\n", device );
        return STATUS_UNSUCCESSFUL;
    }
    if (is_exfat)
    {
        static const char *candidates[] = { "/usr/sbin/mkfs.exfat", "/sbin/mkfs.exfat",
                                            "/usr/bin/mkfs.exfat", "mkfs.exfat", NULL };
        const char *argv[16];
        int i = 0;

        argv[i++] = "mkfs.exfat";
        argv[i++] = "-F";
        if (!params->quick) argv[i++] = "-f";
        argv[i++] = "-s"; argv[i++] = sector_str;
        if (params->cluster_size) { argv[i++] = "-c"; argv[i++] = cluster_str; }
        if (params->label[0]) { argv[i++] = "-L"; argv[i++] = params->label; }
        argv[i++] = "--partition-table=none";
        argv[i++] = device;
        argv[i] = NULL;
        if (run_program( candidates, argv )) { ensure_mounted( device, "exfat", params->label ); return STATUS_SUCCESS; }
        ERR( "fmifs: mkfs.exfat failed on %s\n", device );
        return STATUS_UNSUCCESSFUL;
    }
    /* FAT12/16/32 */
    {
        static const char *candidates[] = { "/usr/sbin/mkfs.fat", "/sbin/mkfs.fat",
                                            "/usr/bin/mkfs.fat", "mkfs.fat", NULL };
        const char *argv[16];
        char fat_bits_str[8];
        int i = 0;

        argv[i++] = "mkfs.fat";
        argv[i++] = "-I";
        if (fat_bits)
        {
            snprintf( fat_bits_str, sizeof(fat_bits_str), "%d", fat_bits );
            argv[i++] = "-F"; argv[i++] = fat_bits_str;
        }
        argv[i++] = "-S"; argv[i++] = sector_str;
        if (params->cluster_size && sector_size &&
            params->cluster_size >= sector_size &&
            params->cluster_size % sector_size == 0)
        {
            snprintf( spc_str, sizeof(spc_str), "%u", params->cluster_size / sector_size );
            argv[i++] = "-s"; argv[i++] = spc_str;
        }
        sanitize_fat_label( params->label, fat_label, sizeof(fat_label) );
        if (fat_label[0]) { argv[i++] = "-n"; argv[i++] = fat_label; }
        argv[i++] = device;
        argv[i] = NULL;
        if (run_program( candidates, argv )) { ensure_mounted( device, "vfat", params->label ); return STATUS_SUCCESS; }
        ERR( "fmifs: mkfs.fat failed on %s\n", device );
        return STATUS_UNSUCCESSFUL;
    }
}

const unixlib_entry_t __wine_unix_call_funcs[] =
{
    format_volume,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_funcs) == unix_funcs_count );

#ifdef _WIN64

const unixlib_entry_t __wine_unix_call_wow64_funcs[] =
{
    format_volume,
};

C_ASSERT( ARRAYSIZE(__wine_unix_call_wow64_funcs) == unix_funcs_count );

#endif /* _WIN64 */
