/*
 * fmifs.dll - File System Management Interface
 *
 * Minimal implementation serving format requests (notably Rufus's
 * NTFS/FAT/exFAT formatting via FormatEx) by delegating the actual
 * formatting to the host mkfs tools through the unix library.
 *
 * Copyright 2026 Kelvin Yuli Andrian
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License as published by the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>

#include "windef.h"
#include "winbase.h"
#include "winternl.h"
#include "winnls.h"
#include "winioctl.h"
#include "ntddstor.h"
#include "unixlib.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(fmifs);

#define FMIFS_CALL( func, params ) WINE_UNIX_CALL( unix_##func, params )

/* FILE_SYSTEM_CALLBACK_COMMAND values as observed from the native
 * fmifs (see e.g. the Rufus sources, which use these values). */
#define FCC_PROGRESS                    0
#define FCC_DONE_WITH_STRUCTURE         1
#define FCC_INCOMPATIBLE_FILE_SYSTEM    3
#define FCC_DONE                        11
#define FCC_STRUCTURE_PROGRESS          15

typedef BOOLEAN (WINAPI *FILE_SYSTEM_CALLBACK)( DWORD Command, ULONG Action, PVOID pData );

BOOL WINAPI DllMain( HINSTANCE instance, DWORD reason, LPVOID reserved )
{
    switch (reason)
    {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls( instance );
        return !__wine_init_unix_call();
    }
    return TRUE;
}

static BOOL notify( FILE_SYSTEM_CALLBACK cb, DWORD command, void *data )
{
    if (!cb) return TRUE;
    return cb( command, 0, data );
}

static WCHAR towupper_w( WCHAR c )
{
    if (c >= 'a' && c <= 'z') return c - 'a' + 'A';
    return c;
}

static BOOL equal_ci_w( const WCHAR *a, const WCHAR *b )
{
    while (*a && *b)
    {
        if (towupper_w( *a ) != towupper_w( *b )) return FALSE;
        a++; b++;
    }
    return *a == *b;
}

/* Case-insensitive compare ignoring a trailing backslash. */
static BOOL equal_ci_w_trim( const WCHAR *a, const WCHAR *b )
{
    size_t la = lstrlenW( a ), lb = lstrlenW( b );
    size_t i;

    if (la && a[la-1] == '\\') la--;
    if (lb && b[lb-1] == '\\') lb--;
    if (la != lb) return FALSE;
    for (i = 0; i < la; i++)
        if (towupper_w( a[i] ) != towupper_w( b[i] )) return FALSE;
    return TRUE;
}

static BOOL prefix_ci( const WCHAR *str, const WCHAR *prefix )
{
    size_t i;

    for (i = 0; prefix[i]; i++)
    {
        if (!str[i] || towupper_w( str[i] ) != towupper_w( prefix[i] )) return FALSE;
    }
    return TRUE;
}

static const WCHAR *find_substr_ci( const WCHAR *str, const WCHAR *sub )
{
    size_t sublen = lstrlenW( sub ), i;

    if (!sublen) return str;
    for (; *str; str++)
    {
        for (i = 0; i < sublen; i++)
        {
            if (!str[i] || towupper_w( str[i] ) != towupper_w( sub[i] )) break;
        }
        if (i == sublen) return str;
    }
    return NULL;
}

static void append_wstr( WCHAR *dst, size_t size, const WCHAR *src )
{
    size_t len = lstrlenW( dst );

    while (*src && len + 1 < size) dst[len++] = *src++;
    dst[len] = 0;
}

static void append_udec( WCHAR *dst, size_t size, unsigned int value )
{
    WCHAR tmp[16];
    int i = 0;
    size_t len = lstrlenW( dst );

    if (!value) tmp[i++] = '0';
    while (value) { tmp[i++] = '0' + (value % 10); value /= 10; }
    while (i > 0 && len + 1 < size) dst[len++] = tmp[--i];
    dst[len] = 0;
}

static BOOL parse_udec( const WCHAR **pp, unsigned int *out )
{
    const WCHAR *p = *pp;
    unsigned int v = 0;

    if (*p < '0' || *p > '9') return FALSE;
    while (*p >= '0' && *p <= '9') { v = v * 10 + (*p - '0'); p++; }
    *pp = p;
    *out = v;
    return TRUE;
}

/* Find the drive letter whose DosDevice target equals `target`. */
static char letter_for_target( const WCHAR *target )
{
    WCHAR buf[512];
    char letter;

    for (letter = 'A'; letter <= 'Z'; letter++)
    {
        WCHAR name[3];

        name[0] = letter;
        name[1] = ':';
        name[2] = 0;
        if (QueryDosDeviceW( name, buf, ARRAY_SIZE(buf) ) && equal_ci_w_trim( buf, target ))
            return letter;
    }
    return 0;
}

/* Resolve a volume root (drive letter path, \\?\Volume{guid}\, or a
 * \Device\HarddiskNPartitionM path) to a drive letter, if it has one. */
static char resolve_letter( const WCHAR *root )
{
    const WCHAR *p;
    WCHAR buf[512];
    char letter;

    if (!root) return 0;

    /* Direct letter: "X:", "X:\...", "\\.\X:..." */
    for (p = root; *p; p++)
    {
        WCHAR c = *p;
        if (((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) && p[1] == ':' &&
            ((c >= 'a' ? c - 'a' : c - 'A') < 26))
        {
            /* Must be a drive root rather than an embedded colon. */
            if (p == root || p[-1] == '\\' || p[-1] == '.')
                return (char)towupper_w( c );
        }
    }

    /* GUID volume: "\\?\Volume{guid}\" */
    if ((p = find_substr_ci( root, L"Volume{" )))
    {
        const WCHAR *end = p;
        WCHAR guidvol[80];
        char c;

        while (*end && *end != '}') end++;
        if (*end == '}')
        {
            size_t len = (size_t)(end - p) + 1;

            guidvol[0] = 0;
            append_wstr( guidvol, ARRAY_SIZE(guidvol), L"\\\\?\\" );
            if (len >= ARRAY_SIZE(guidvol) - 6) len = ARRAY_SIZE(guidvol) - 6;
            memcpy( guidvol + lstrlenW( guidvol ), p, len * sizeof(WCHAR) );
            guidvol[lstrlenW( guidvol ) + len] = 0;
            append_wstr( guidvol, ARRAY_SIZE(guidvol), L"\\" );

            for (c = 'A'; c <= 'Z'; c++)
            {
                WCHAR mount[4], volname[96];

                mount[0] = c; mount[1] = ':'; mount[2] = '\\'; mount[3] = 0;
                if (GetVolumeNameForVolumeMountPointW( mount, volname, ARRAY_SIZE(volname) ) &&
                    equal_ci_w_trim( volname, guidvol ))
                    return c;
            }
        }
    }

    /* "\\?\GLOBALROOT\Device\Harddisk1Partition2" style names */
    if ((p = find_substr_ci( root, L"Harddisk" )))
    {
        const WCHAR *q = p + 8;
        unsigned int disk, part;

        if (parse_udec( &q, &disk ) && prefix_ci( q, L"Partition" ))
        {
            const WCHAR *r = q + 9;

            if (parse_udec( &r, &part ))
            {
                WCHAR name[64];

                name[0] = 0;
                append_wstr( name, ARRAY_SIZE(name), L"Harddisk" );
                append_udec( name, ARRAY_SIZE(name), disk );
                append_wstr( name, ARRAY_SIZE(name), L"Partition" );
                append_udec( name, ARRAY_SIZE(name), part );
                if (QueryDosDeviceW( name, buf, ARRAY_SIZE(buf) ) &&
                    (letter = letter_for_target( buf )))
                    return letter;
            }
        }
    }

    /* Generic: strip well-known prefixes and compare DosDevice targets. */
    p = root;
    if (prefix_ci( p, L"\\\\?\\GLOBALROOT\\" )) p += 15;
    else if (prefix_ci( p, L"\\\\?\\" )) p += 4;
    else if (prefix_ci( p, L"\\\\.\\" )) p += 4;
    if (prefix_ci( p, L"Device\\" )) p += 7;
    if (p != root && QueryDosDeviceW( p, buf, ARRAY_SIZE(buf) ))
        return letter_for_target( buf );

    TRACE( "fmifs: no drive letter for root %s\n", debugstr_w( root ) );
    return 0;
}

static void fill_extents( const WCHAR *root, struct format_volume_params *params )
{
    HANDLE handle;
    WCHAR root2[512];

    params->disk_number = (unsigned int)-1;
    handle = CreateFileW( root, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          NULL, OPEN_EXISTING, 0, NULL );
    if (handle == INVALID_HANDLE_VALUE && lstrlenW( root ) < ARRAY_SIZE(root2) - 1 &&
        (lstrlenW( root ) == 0 || root[lstrlenW( root ) - 1] != '\\'))
    {
        lstrcpyW( root2, root );
        lstrcatW( root2, L"\\" );
        handle = CreateFileW( root2, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                              NULL, OPEN_EXISTING, 0, NULL );
    }
    if (handle == INVALID_HANDLE_VALUE)
    {
        TRACE( "fmifs: cannot open %s for extents (err %lu)\n",
               debugstr_w( root ), GetLastError() );
        return;
    }
    {
        VOLUME_DISK_EXTENTS ext;
        DWORD ret = 0;

        if (DeviceIoControl( handle, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, NULL, 0,
                             &ext, sizeof(ext), &ret, NULL ) &&
            ret >= sizeof(DWORD) && ext.NumberOfDiskExtents >= 1 &&
            ret >= FIELD_OFFSET( VOLUME_DISK_EXTENTS, Extents ) + sizeof(DISK_EXTENT))
        {
            unsigned long long off = (unsigned long long)ext.Extents[0].StartingOffset.QuadPart;
            unsigned long long len = (unsigned long long)ext.Extents[0].ExtentLength.QuadPart;

            params->disk_number = ext.Extents[0].DiskNumber;
            params->starting_offset_lo = (unsigned int)off;
            params->starting_offset_hi = (unsigned int)(off >> 32);
            params->extent_length_lo = (unsigned int)len;
            params->extent_length_hi = (unsigned int)(len >> 32);
        }
    }
    {
        unsigned char buf[1024];
        STORAGE_PROPERTY_QUERY query;
        DWORD ret = 0;

        query.PropertyId = StorageDeviceProperty;
        query.QueryType = PropertyStandardQuery;
        if (DeviceIoControl( handle, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query),
                             buf, sizeof(buf), &ret, NULL ) &&
            ret > FIELD_OFFSET( STORAGE_DEVICE_DESCRIPTOR, SerialNumberOffset ))
        {
            STORAGE_DEVICE_DESCRIPTOR *desc = (STORAGE_DEVICE_DESCRIPTOR *)buf;

            if (desc->SerialNumberOffset && desc->SerialNumberOffset < ret)
            {
                const char *serial = (const char *)buf + desc->SerialNumberOffset;
                size_t len = 0;

                while (serial[len] && len < sizeof(params->serial) - 1)
                {
                    params->serial[len] = serial[len];
                    len++;
                }
                params->serial[len] = 0;
                while (len && (params->serial[len-1] == ' ' || params->serial[len-1] == '\t'))
                    params->serial[--len] = 0;
            }
        }
    }
    CloseHandle( handle );
}

static void wide_to_utf8( const WCHAR *src, char *dst, size_t size )
{
    if (!src) { dst[0] = 0; return; }
    if (!WideCharToMultiByte( CP_UTF8, 0, src, -1, dst, (int)size, NULL, NULL ))
        dst[0] = 0;
    dst[size-1] = 0;
}

static BOOL fs_supported( const WCHAR *fsname )
{
    static const WCHAR *supported[] =
    {
        L"NTFS", L"FAT", L"FAT12", L"FAT16", L"FAT32", L"exFAT", NULL
    };
    int i;

    if (!fsname) return FALSE;
    for (i = 0; supported[i]; i++)
        if (equal_ci_w( fsname, supported[i] )) return TRUE;
    return FALSE;
}

/***********************************************************************
 * FormatEx (fmifs.@)
 */
void WINAPI FormatEx( WCHAR *drive_root, MEDIA_TYPE media_type, WCHAR *fs_name,
                      WCHAR *label, BOOL quick_format,
                      ULONG desired_unit_allocation_size, FILE_SYSTEM_CALLBACK callback )
{
    struct format_volume_params params;
    NTSTATUS status;
    BOOLEAN ok;
    DWORD percent = 0;

    memset( &params, 0, sizeof(params) );
    TRACE( "fmifs: FormatEx root=%s fs=%s label=%s quick=%d cluster=%lu media=%d\n",
           debugstr_w( drive_root ), debugstr_w( fs_name ), debugstr_w( label ),
           quick_format, desired_unit_allocation_size, (int)media_type );

    if (!fs_supported( fs_name ))
    {
        ERR( "fmifs: unsupported filesystem %s\n", debugstr_w( fs_name ) );
        notify( callback, FCC_INCOMPATIBLE_FILE_SYSTEM, NULL );
        ok = FALSE;
        notify( callback, FCC_DONE, &ok );
        return;
    }

    params.drive_letter = resolve_letter( drive_root );
    fill_extents( drive_root, &params );
    wide_to_utf8( fs_name, params.filesystem, sizeof(params.filesystem) );
    wide_to_utf8( label, params.label, sizeof(params.label) );
    params.cluster_size = desired_unit_allocation_size;
    params.quick = quick_format ? 1 : 0;

    notify( callback, FCC_PROGRESS, &percent );
    notify( callback, FCC_STRUCTURE_PROGRESS, NULL );

    status = FMIFS_CALL( format_volume, &params );
    ok = (status == 0);
    TRACE( "fmifs: format_volume status 0x%lx (ok %d)\n", status, ok );

    percent = 100;
    notify( callback, FCC_PROGRESS, &percent );
    notify( callback, FCC_DONE, &ok );
}

/***********************************************************************
 * Chkdsk (fmifs.@)
 *
 * Volumes we format are freshly created and clean, so the check is a
 * successful no-op with the usual progress callbacks.
 */
LONG WINAPI Chkdsk( WCHAR *drive_root, WCHAR *fs_name, BOOL correct_errors,
                    BOOL verbose, BOOL check_only_if_dirty, BOOL scan_drive,
                    PVOID unused2, PVOID unused3, FILE_SYSTEM_CALLBACK callback )
{
    DWORD percent = 100;
    BOOLEAN ok = TRUE;

    TRACE( "fmifs: Chkdsk root=%s fs=%s (no-op success)\n",
           debugstr_w( drive_root ), debugstr_w( fs_name ) );
    notify( callback, FCC_PROGRESS, &percent );
    notify( callback, FCC_DONE_WITH_STRUCTURE, NULL );
    notify( callback, FCC_DONE, &ok );
    return 0;
}

/***********************************************************************
 * EnableVolumeCompression (fmifs.@)
 */
BOOLEAN WINAPI EnableVolumeCompression( WCHAR *drive_root, ULONG compression_flags )
{
    FIXME( "fmifs: EnableVolumeCompression root=%s flags=%lu not supported\n",
           debugstr_w( drive_root ), compression_flags );
    return FALSE;
}
