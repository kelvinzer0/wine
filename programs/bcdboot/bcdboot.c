/*
 * BCDBoot - Wine-compatible bcdboot program
 *
 * Copyright (C) 2026 Kelvin Yuli Andrian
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
 * Foundation, Inc., 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>
#include <stdio.h>
#include <windef.h>
#include <winbase.h>
#include <wincon.h>

static void print_usage( void )
{
    fwprintf( stdout,
              L"Boot Configuration Data Store Initializer Tool\n\n"
              L"Syntax:\n"
              L"    bcdboot <windows_directory> [/s <boot_partition>] [/v] [/f <firmware>]\n"
              L"        [/l <locale>] [/c] [/d] [/addlast]\n\n"
              L"    <windows_directory>  Source of Windows boot files (e.g. C:\\Windows)\n"
              L"    /s <partition>       Volume letter of the boot partition to copy to\n"
              L"    /v                   Verbose output\n"
              L"    /f <firmware>        Firmware type: BIOS, UEFI or ALL\n"
              L"    /l <locale>          Locale for the boot configuration data\n"
              L"    /c                   Use BCD template from existing store\n"
              L"    /d                   Display detailed errors\n"
              L"    /addlast             Place entry last in BCD boot order\n" );
}

int wmain( int argc, wchar_t **argv )
{
    DWORD attrs;
    int i;

    if (argc < 2 || (argc >= 2 && (!wcscmp( argv[1], L"/?" ) || !wcscmp( argv[1], L"-?" ) ||
                                   !wcscmp( argv[1], L"/h" ) || !wcscmp( argv[1], L"-h" ))))
    {
        print_usage();
        return 1;
    }

    /* Validate the source Windows directory like the real tool does. */
    attrs = GetFileAttributesW( argv[1] );
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
    {
        fwprintf( stderr, L"Failure when attempting to copy boot files.\n" );
        return 1;
    }

    /* Accept (and validate the shape of) the documented options. */
    for (i = 2; i < argc; i++)
    {
        if (argv[i][0] != L'/' && argv[i][0] != L'-')
        {
            fwprintf( stderr, L"Failure when attempting to copy boot files.\n" );
            return 1;
        }
        if (!wcscmp( argv[i], L"/s" ) || !wcscmp( argv[i], L"/f" ) || !wcscmp( argv[i], L"/l" ))
        {
            if (++i >= argc)
            {
                fwprintf( stderr, L"Failure when attempting to copy boot files.\n" );
                return 1;
            }
        }
    }

    /* Wine ships no boot manager/BCD templates to copy, so actually
     * creating boot files is not implemented (same NYI pattern as other
     * Wine builtin programs). Report it honestly instead of faking
     * success. */
    fwprintf( stderr, L"bcdboot: copying boot files is not implemented in Wine\n" );
    SetLastError( ERROR_NOT_SUPPORTED );
    return 1;
}
