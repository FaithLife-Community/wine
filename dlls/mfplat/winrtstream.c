/*
 * IStream on top of a Windows.Storage.Streams.IRandomAccessStream
 *
 * Copyright 2026 John Goodman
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

#define COBJMACROS
#include <stdarg.h>

#include "windef.h"
#include "winbase.h"
#include "objidl.h"
#include "winstring.h"
#include "roapi.h"

#include "initguid.h"
#define WIDL_using_Windows_Foundation
#define WIDL_using_Windows_Storage_Streams
#include "windows.foundation.h"
#include "windows.storage.streams.h"
#include "robuffer.h"

#include "mfplat_private.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(mfplat);

struct read_handler
{
    IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32 IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32_iface;
    LONG refcount;
    HANDLE event;
};

static struct read_handler *impl_from_read_handler( IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32 *iface )
{
    return CONTAINING_RECORD( iface, struct read_handler, IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32_iface );
}

static HRESULT WINAPI read_handler_QueryInterface( IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32 *iface,
        REFIID iid, void **out )
{
    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32 ))
    {
        IUnknown_AddRef( iface );
        *out = iface;
        return S_OK;
    }

    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI read_handler_AddRef( IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32 *iface )
{
    struct read_handler *handler = impl_from_read_handler( iface );
    return InterlockedIncrement( &handler->refcount );
}

static ULONG WINAPI read_handler_Release( IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32 *iface )
{
    struct read_handler *handler = impl_from_read_handler( iface );
    ULONG refcount = InterlockedDecrement( &handler->refcount );

    if (!refcount)
    {
        CloseHandle( handler->event );
        free( handler );
    }
    return refcount;
}

static HRESULT WINAPI read_handler_Invoke( IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32 *iface,
        IAsyncOperationWithProgress_IBuffer_UINT32 *operation, AsyncStatus status )
{
    struct read_handler *handler = impl_from_read_handler( iface );
    SetEvent( handler->event );
    return S_OK;
}

static const IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32Vtbl read_handler_vtbl =
{
    read_handler_QueryInterface,
    read_handler_AddRef,
    read_handler_Release,
    read_handler_Invoke,
};

struct winrt_stream
{
    IStream IStream_iface;
    LONG refcount;
    IRandomAccessStream *stream;
    IInputStream *input;
    IBufferFactory *buffer_factory;
};

static struct winrt_stream *impl_from_IStream( IStream *iface )
{
    return CONTAINING_RECORD( iface, struct winrt_stream, IStream_iface );
}

static HRESULT WINAPI winrt_stream_QueryInterface( IStream *iface, REFIID iid, void **out )
{
    if (IsEqualGUID( iid, &IID_IUnknown ) || IsEqualGUID( iid, &IID_ISequentialStream ) ||
        IsEqualGUID( iid, &IID_IStream ))
    {
        IStream_AddRef( iface );
        *out = iface;
        return S_OK;
    }

    WARN( "Unsupported %s.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI winrt_stream_AddRef( IStream *iface )
{
    struct winrt_stream *stream = impl_from_IStream( iface );
    ULONG refcount = InterlockedIncrement( &stream->refcount );
    TRACE( "%p, refcount %lu.\n", iface, refcount );
    return refcount;
}

static ULONG WINAPI winrt_stream_Release( IStream *iface )
{
    struct winrt_stream *stream = impl_from_IStream( iface );
    ULONG refcount = InterlockedDecrement( &stream->refcount );

    TRACE( "%p, refcount %lu.\n", iface, refcount );

    if (!refcount)
    {
        IBufferFactory_Release( stream->buffer_factory );
        IInputStream_Release( stream->input );
        IRandomAccessStream_Release( stream->stream );
        free( stream );
    }
    return refcount;
}

static HRESULT wait_read( IAsyncOperationWithProgress_IBuffer_UINT32 *operation, IBuffer **result )
{
    struct read_handler *handler;
    HRESULT hr;

    if (!(handler = calloc( 1, sizeof(*handler) ))) return E_OUTOFMEMORY;
    handler->IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32_iface.lpVtbl = &read_handler_vtbl;
    handler->refcount = 1;
    if (!(handler->event = CreateEventW( NULL, TRUE, FALSE, NULL )))
    {
        free( handler );
        return HRESULT_FROM_WIN32( GetLastError() );
    }

    /* The handler is invoked at once if the operation has already completed. */
    if (SUCCEEDED(hr = IAsyncOperationWithProgress_IBuffer_UINT32_put_Completed( operation,
            &handler->IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32_iface )))
    {
        WaitForSingleObject( handler->event, INFINITE );
        hr = IAsyncOperationWithProgress_IBuffer_UINT32_GetResults( operation, result );
    }

    IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32_Release(
            &handler->IAsyncOperationWithProgressCompletedHandler_IBuffer_UINT32_iface );
    return hr;
}

static HRESULT WINAPI winrt_stream_Read( IStream *iface, void *data, ULONG size, ULONG *ret_read )
{
    struct winrt_stream *stream = impl_from_IStream( iface );
    IAsyncOperationWithProgress_IBuffer_UINT32 *operation;
    IBufferByteAccess *byte_access;
    IBuffer *buffer, *result;
    ULONG read = 0;
    UINT32 length;
    BYTE *bytes;
    HRESULT hr;

    TRACE( "%p, %p, %lu, %p.\n", iface, data, size, ret_read );

    if (FAILED(hr = IBufferFactory_Create( stream->buffer_factory, size, &buffer )))
        return hr;

    /* A stream may return fewer bytes than asked for before its end. */
    while (read < size)
    {
        if (FAILED(hr = IBuffer_put_Length( buffer, 0 ))) break;
        if (FAILED(hr = IInputStream_ReadAsync( stream->input, buffer, size - read, InputStreamOptions_None, &operation )))
            break;
        hr = wait_read( operation, &result );
        IAsyncOperationWithProgress_IBuffer_UINT32_Release( operation );
        if (FAILED(hr)) break;

        if (SUCCEEDED(hr = IBuffer_get_Length( result, &length )) && length &&
            SUCCEEDED(hr = IBuffer_QueryInterface( result, &IID_IBufferByteAccess, (void **)&byte_access )))
        {
            if (SUCCEEDED(hr = IBufferByteAccess_Buffer( byte_access, &bytes )))
                memcpy( (BYTE *)data + read, bytes, length );
            IBufferByteAccess_Release( byte_access );
        }
        IBuffer_Release( result );
        if (FAILED(hr) || !length) break;
        read += length;
    }

    IBuffer_Release( buffer );
    if (ret_read) *ret_read = read;
    if (FAILED(hr)) return hr;
    return read == size ? S_OK : S_FALSE;
}

static HRESULT WINAPI winrt_stream_Write( IStream *iface, const void *data, ULONG size, ULONG *written )
{
    FIXME( "%p, %p, %lu, %p stub!\n", iface, data, size, written );
    return STG_E_ACCESSDENIED;
}

static HRESULT WINAPI winrt_stream_Seek( IStream *iface, LARGE_INTEGER offset, DWORD origin, ULARGE_INTEGER *new_pos )
{
    struct winrt_stream *stream = impl_from_IStream( iface );
    UINT64 position, size;
    HRESULT hr;

    TRACE( "%p, %s, %lu, %p.\n", iface, wine_dbgstr_longlong(offset.QuadPart), origin, new_pos );

    switch (origin)
    {
    case STREAM_SEEK_SET:
        position = offset.QuadPart;
        break;
    case STREAM_SEEK_CUR:
        if (FAILED(hr = IRandomAccessStream_get_Position( stream->stream, &position ))) return hr;
        position += offset.QuadPart;
        break;
    case STREAM_SEEK_END:
        if (FAILED(hr = IRandomAccessStream_get_Size( stream->stream, &size ))) return hr;
        position = size + offset.QuadPart;
        break;
    default:
        return STG_E_INVALIDFUNCTION;
    }

    if (FAILED(hr = IRandomAccessStream_Seek( stream->stream, position ))) return hr;
    if (new_pos) new_pos->QuadPart = position;
    return S_OK;
}

static HRESULT WINAPI winrt_stream_SetSize( IStream *iface, ULARGE_INTEGER size )
{
    struct winrt_stream *stream = impl_from_IStream( iface );
    TRACE( "%p, %s.\n", iface, wine_dbgstr_longlong(size.QuadPart) );
    return IRandomAccessStream_put_Size( stream->stream, size.QuadPart );
}

static HRESULT WINAPI winrt_stream_CopyTo( IStream *iface, IStream *dest, ULARGE_INTEGER size,
        ULARGE_INTEGER *read, ULARGE_INTEGER *written )
{
    FIXME( "%p, %p, %s, %p, %p stub!\n", iface, dest, wine_dbgstr_longlong(size.QuadPart), read, written );
    return E_NOTIMPL;
}

static HRESULT WINAPI winrt_stream_Commit( IStream *iface, DWORD flags )
{
    TRACE( "%p, %#lx.\n", iface, flags );
    return S_OK;
}

static HRESULT WINAPI winrt_stream_Revert( IStream *iface )
{
    TRACE( "%p.\n", iface );
    return S_OK;
}

static HRESULT WINAPI winrt_stream_LockRegion( IStream *iface, ULARGE_INTEGER offset, ULARGE_INTEGER size, DWORD type )
{
    TRACE( "%p.\n", iface );
    return STG_E_INVALIDFUNCTION;
}

static HRESULT WINAPI winrt_stream_UnlockRegion( IStream *iface, ULARGE_INTEGER offset, ULARGE_INTEGER size, DWORD type )
{
    TRACE( "%p.\n", iface );
    return STG_E_INVALIDFUNCTION;
}

static HRESULT WINAPI winrt_stream_Stat( IStream *iface, STATSTG *stat, DWORD flags )
{
    struct winrt_stream *stream = impl_from_IStream( iface );
    UINT64 size;
    HRESULT hr;

    TRACE( "%p, %p, %#lx.\n", iface, stat, flags );

    if (FAILED(hr = IRandomAccessStream_get_Size( stream->stream, &size ))) return hr;

    memset( stat, 0, sizeof(*stat) );
    stat->type = STGTY_STREAM;
    stat->cbSize.QuadPart = size;
    stat->grfMode = STGM_READ;
    return S_OK;
}

static HRESULT WINAPI winrt_stream_Clone( IStream *iface, IStream **out )
{
    FIXME( "%p, %p stub!\n", iface, out );
    return E_NOTIMPL;
}

static const IStreamVtbl winrt_stream_vtbl =
{
    winrt_stream_QueryInterface,
    winrt_stream_AddRef,
    winrt_stream_Release,
    winrt_stream_Read,
    winrt_stream_Write,
    winrt_stream_Seek,
    winrt_stream_SetSize,
    winrt_stream_CopyTo,
    winrt_stream_Commit,
    winrt_stream_Revert,
    winrt_stream_LockRegion,
    winrt_stream_UnlockRegion,
    winrt_stream_Stat,
    winrt_stream_Clone,
};

HRESULT create_stream_on_random_access_stream( IUnknown *unknown, IStream **out )
{
    static const WCHAR buffer_class[] = L"Windows.Storage.Streams.Buffer";
    struct winrt_stream *object;
    HSTRING_HEADER header;
    HSTRING class_name;
    HRESULT hr;

    if (!(object = calloc( 1, sizeof(*object) ))) return E_OUTOFMEMORY;
    object->IStream_iface.lpVtbl = &winrt_stream_vtbl;
    object->refcount = 1;

    if (FAILED(hr = IUnknown_QueryInterface( unknown, &IID_IRandomAccessStream, (void **)&object->stream )))
    {
        free( object );
        return hr;
    }
    if (FAILED(hr = IRandomAccessStream_QueryInterface( object->stream, &IID_IInputStream, (void **)&object->input )))
    {
        IRandomAccessStream_Release( object->stream );
        free( object );
        return hr;
    }
    if (FAILED(hr = WindowsCreateStringReference( buffer_class, wcslen( buffer_class ), &header, &class_name ))
            || FAILED(hr = RoGetActivationFactory( class_name, &IID_IBufferFactory, (void **)&object->buffer_factory )))
    {
        IInputStream_Release( object->input );
        IRandomAccessStream_Release( object->stream );
        free( object );
        return hr;
    }

    *out = &object->IStream_iface;
    return S_OK;
}
