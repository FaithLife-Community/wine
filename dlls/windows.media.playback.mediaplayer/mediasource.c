/* WinRT Windows.Media.Core.MediaSource Implementation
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

#include "private.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(mediaplayer);

struct media_source
{
    IMediaSource IMediaSource_iface;
    IMediaSource2 IMediaSource2_iface;
    IClosable IClosable_iface;
    IMediaPlaybackSource IMediaPlaybackSource_iface;
    LONG ref;

    IMFByteStream *stream;
    BSTR url;
    struct list open_completed;
};

static inline struct media_source *impl_from_IMediaSource( IMediaSource *iface )
{
    return CONTAINING_RECORD( iface, struct media_source, IMediaSource_iface );
}

static HRESULT WINAPI media_source_QueryInterface( IMediaSource *iface, REFIID iid, void **out )
{
    struct media_source *impl = impl_from_IMediaSource( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IInspectable ) ||
        IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaSource ))
    {
        *out = &impl->IMediaSource_iface;
        IInspectable_AddRef( *out );
        return S_OK;
    }

    if (IsEqualGUID( iid, &IID_IMediaSource2 ))
    {
        *out = &impl->IMediaSource2_iface;
        IInspectable_AddRef( *out );
        return S_OK;
    }

    if (IsEqualGUID( iid, &IID_IClosable ))
    {
        *out = &impl->IClosable_iface;
        IInspectable_AddRef( *out );
        return S_OK;
    }

    if (IsEqualGUID( iid, &IID_IMediaPlaybackSource ))
    {
        *out = &impl->IMediaPlaybackSource_iface;
        IInspectable_AddRef( *out );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI media_source_AddRef( IMediaSource *iface )
{
    struct media_source *impl = impl_from_IMediaSource( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI media_source_Release( IMediaSource *iface )
{
    struct media_source *impl = impl_from_IMediaSource( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );

    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );

    if (!ref)
    {
        if (impl->stream) IMFByteStream_Release( impl->stream );
        SysFreeString( impl->url );
        typed_event_handlers_clear( &impl->open_completed );
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI media_source_GetIids( IMediaSource *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_source_GetRuntimeClassName( IMediaSource *iface, HSTRING *class_name )
{
    TRACE( "iface %p, class_name %p.\n", iface, class_name );
    return WindowsCreateString( RuntimeClass_Windows_Media_Core_MediaSource,
                                wcslen( RuntimeClass_Windows_Media_Core_MediaSource ), class_name );
}

static HRESULT WINAPI media_source_GetTrustLevel( IMediaSource *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static const struct IMediaSourceVtbl media_source_vtbl =
{
    media_source_QueryInterface,
    media_source_AddRef,
    media_source_Release,
    /* IInspectable methods */
    media_source_GetIids,
    media_source_GetRuntimeClassName,
    media_source_GetTrustLevel,
};

DEFINE_IINSPECTABLE( media_source2, IMediaSource2, struct media_source, IMediaSource_iface )

static HRESULT WINAPI media_source2_add_OpenOperationCompleted( IMediaSource2 *iface, ITypedEventHandler_MediaSource_IInspectable *handler,
                                                                EventRegistrationToken *token )
{
    struct media_source *impl = impl_from_IMediaSource2( iface );
    TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );
    if (!handler) return E_INVALIDARG;
    return typed_event_handlers_append( &impl->open_completed, (ITypedEventHandler_IInspectable_IInspectable *)handler, token );
}

static HRESULT WINAPI media_source2_remove_OpenOperationCompleted( IMediaSource2 *iface, EventRegistrationToken token )
{
    struct media_source *impl = impl_from_IMediaSource2( iface );
    TRACE( "iface %p, token %#I64x.\n", iface, token.value );
    return typed_event_handlers_remove( &impl->open_completed, &token );
}

static HRESULT WINAPI media_source2_get_CustomProperties( IMediaSource2 *iface, IPropertySet **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_source2_get_Duration( IMediaSource2 *iface, IReference_TimeSpan **value )
{
    FIXME( "iface %p, value %p semi-stub!\n", iface, value );
    if (!value) return E_POINTER;
    *value = NULL; /* not known until a player opens it */
    return S_OK;
}

static HRESULT WINAPI media_source2_get_IsOpen( IMediaSource2 *iface, boolean *value )
{
    FIXME( "iface %p, value %p semi-stub!\n", iface, value );
    if (!value) return E_POINTER;
    *value = FALSE;
    return S_OK;
}

static HRESULT WINAPI media_source2_get_ExternalTimedTextSources( IMediaSource2 *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_source2_get_ExternalTimedMetadataTracks( IMediaSource2 *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static const struct IMediaSource2Vtbl media_source2_vtbl =
{
    media_source2_QueryInterface,
    media_source2_AddRef,
    media_source2_Release,
    /* IInspectable methods */
    media_source2_GetIids,
    media_source2_GetRuntimeClassName,
    media_source2_GetTrustLevel,
    /* IMediaSource2 methods */
    media_source2_add_OpenOperationCompleted,
    media_source2_remove_OpenOperationCompleted,
    media_source2_get_CustomProperties,
    media_source2_get_Duration,
    media_source2_get_IsOpen,
    media_source2_get_ExternalTimedTextSources,
    media_source2_get_ExternalTimedMetadataTracks,
};

DEFINE_IINSPECTABLE( media_source_closable, IClosable, struct media_source, IMediaSource_iface )

static HRESULT WINAPI media_source_closable_Close( IClosable *iface )
{
    struct media_source *impl = impl_from_IClosable( iface );
    IMFByteStream *stream;

    TRACE( "iface %p.\n", iface );

    if ((stream = InterlockedExchangePointer( (void **)&impl->stream, NULL )))
    {
        IMFByteStream_Close( stream );
        IMFByteStream_Release( stream );
    }
    return S_OK;
}

static const struct IClosableVtbl media_source_closable_vtbl =
{
    media_source_closable_QueryInterface,
    media_source_closable_AddRef,
    media_source_closable_Release,
    /* IInspectable methods */
    media_source_closable_GetIids,
    media_source_closable_GetRuntimeClassName,
    media_source_closable_GetTrustLevel,
    /* IClosable methods */
    media_source_closable_Close,
};

DEFINE_IINSPECTABLE( media_source_playback_source, IMediaPlaybackSource, struct media_source, IMediaSource_iface )

static const struct IMediaPlaybackSourceVtbl media_source_playback_source_vtbl =
{
    media_source_playback_source_QueryInterface,
    media_source_playback_source_AddRef,
    media_source_playback_source_Release,
    /* IInspectable methods */
    media_source_playback_source_GetIids,
    media_source_playback_source_GetRuntimeClassName,
    media_source_playback_source_GetTrustLevel,
};

/* Returns the byte stream (if any) and URL (if any) of one of our MediaSource objects. */
HRESULT media_source_get_stream( IMediaPlaybackSource *source, IMFByteStream **stream, BSTR *url )
{
    struct media_source *impl;

    if (source->lpVtbl != &media_source_playback_source_vtbl)
    {
        FIXME( "Unsupported playback source %p.\n", source );
        return E_INVALIDARG;
    }
    impl = impl_from_IMediaPlaybackSource( source );

    if ((*stream = impl->stream)) IMFByteStream_AddRef( *stream );
    *url = NULL;
    if (impl->url && !(*url = SysAllocString( impl->url )))
    {
        if (*stream) IMFByteStream_Release( *stream );
        return E_OUTOFMEMORY;
    }
    if (!*stream && !*url) return RO_E_CLOSED;
    return S_OK;
}

static HRESULT media_source_create( IMFByteStream *stream, const WCHAR *url, IMediaSource2 **out )
{
    struct media_source *impl;

    if (!(impl = calloc( 1, sizeof(*impl) ))) return E_OUTOFMEMORY;
    impl->IMediaSource_iface.lpVtbl = &media_source_vtbl;
    impl->IMediaSource2_iface.lpVtbl = &media_source2_vtbl;
    list_init( &impl->open_completed );
    impl->IClosable_iface.lpVtbl = &media_source_closable_vtbl;
    impl->IMediaPlaybackSource_iface.lpVtbl = &media_source_playback_source_vtbl;
    impl->ref = 1;

    if (url && !(impl->url = SysAllocString( url )))
    {
        free( impl );
        return E_OUTOFMEMORY;
    }
    if ((impl->stream = stream)) IMFByteStream_AddRef( stream );

    *out = &impl->IMediaSource2_iface;
    return S_OK;
}

struct media_source_statics
{
    IActivationFactory IActivationFactory_iface;
    IMediaSourceStatics IMediaSourceStatics_iface;
    LONG ref;
};

static inline struct media_source_statics *impl_from_IActivationFactory( IActivationFactory *iface )
{
    return CONTAINING_RECORD( iface, struct media_source_statics, IActivationFactory_iface );
}

static HRESULT WINAPI factory_QueryInterface( IActivationFactory *iface, REFIID iid, void **out )
{
    struct media_source_statics *impl = impl_from_IActivationFactory( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IInspectable ) ||
        IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IActivationFactory ))
    {
        *out = &impl->IActivationFactory_iface;
        IInspectable_AddRef( *out );
        return S_OK;
    }

    if (IsEqualGUID( iid, &IID_IMediaSourceStatics ))
    {
        *out = &impl->IMediaSourceStatics_iface;
        IInspectable_AddRef( *out );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI factory_AddRef( IActivationFactory *iface )
{
    struct media_source_statics *impl = impl_from_IActivationFactory( iface );
    return InterlockedIncrement( &impl->ref );
}

static ULONG WINAPI factory_Release( IActivationFactory *iface )
{
    struct media_source_statics *impl = impl_from_IActivationFactory( iface );
    return InterlockedDecrement( &impl->ref );
}

static HRESULT WINAPI factory_GetIids( IActivationFactory *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI factory_GetRuntimeClassName( IActivationFactory *iface, HSTRING *class_name )
{
    FIXME( "iface %p, class_name %p stub!\n", iface, class_name );
    return E_NOTIMPL;
}

static HRESULT WINAPI factory_GetTrustLevel( IActivationFactory *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI factory_ActivateInstance( IActivationFactory *iface, IInspectable **instance )
{
    FIXME( "iface %p, instance %p stub!\n", iface, instance );
    return E_NOTIMPL;
}

static const struct IActivationFactoryVtbl factory_vtbl =
{
    factory_QueryInterface,
    factory_AddRef,
    factory_Release,
    /* IInspectable methods */
    factory_GetIids,
    factory_GetRuntimeClassName,
    factory_GetTrustLevel,
    /* IActivationFactory methods */
    factory_ActivateInstance,
};

DEFINE_IINSPECTABLE( statics, IMediaSourceStatics, struct media_source_statics, IActivationFactory_iface )

static HRESULT WINAPI statics_CreateFromAdaptiveMediaSource( IMediaSourceStatics *iface, IInspectable *media_source,
                                                             IMediaSource2 **result )
{
    FIXME( "iface %p, media_source %p, result %p stub!\n", iface, media_source, result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromMediaStreamSource( IMediaSourceStatics *iface, IInspectable *media_source,
                                                           IMediaSource2 **result )
{
    FIXME( "iface %p, media_source %p, result %p stub!\n", iface, media_source, result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromMseStreamSource( IMediaSourceStatics *iface, IInspectable *media_source,
                                                         IMediaSource2 **result )
{
    FIXME( "iface %p, media_source %p, result %p stub!\n", iface, media_source, result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromIMediaSource( IMediaSourceStatics *iface, IMediaSource *media_source,
                                                      IMediaSource2 **result )
{
    FIXME( "iface %p, media_source %p, result %p stub!\n", iface, media_source, result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromStorageFile( IMediaSourceStatics *iface, IStorageFile *file,
                                                     IMediaSource2 **result )
{
    FIXME( "iface %p, file %p, result %p stub!\n", iface, file, result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromStream( IMediaSourceStatics *iface, IRandomAccessStream *stream,
                                                HSTRING content_type, IMediaSource2 **result )
{
    IMFByteStream *byte_stream;
    IMFAttributes *attributes;
    HRESULT hr;

    TRACE( "iface %p, stream %p, content_type %s, result %p.\n", iface, stream, debugstr_hstring( content_type ), result );

    if (!stream || !result) return E_POINTER;

    if (FAILED(hr = MFCreateMFByteStreamOnStreamEx( (IUnknown *)stream, &byte_stream )))
        return hr;

    if (!WindowsIsStringEmpty( content_type ) &&
        SUCCEEDED(IMFByteStream_QueryInterface( byte_stream, &IID_IMFAttributes, (void **)&attributes )))
    {
        IMFAttributes_SetString( attributes, &MF_BYTESTREAM_CONTENT_TYPE, WindowsGetStringRawBuffer( content_type, NULL ) );
        IMFAttributes_Release( attributes );
    }

    hr = media_source_create( byte_stream, NULL, result );
    IMFByteStream_Release( byte_stream );
    return hr;
}

static HRESULT WINAPI statics_CreateFromStreamReference( IMediaSourceStatics *iface, IRandomAccessStreamReference *stream,
                                                         HSTRING content_type, IMediaSource2 **result )
{
    FIXME( "iface %p, stream %p, content_type %s, result %p stub!\n", iface, stream, debugstr_hstring( content_type ), result );
    return E_NOTIMPL;
}

static HRESULT WINAPI statics_CreateFromUri( IMediaSourceStatics *iface, IUriRuntimeClass *uri, IMediaSource2 **result )
{
    HSTRING str;
    HRESULT hr;

    TRACE( "iface %p, uri %p, result %p.\n", iface, uri, result );

    if (!uri || !result) return E_POINTER;
    if (FAILED(hr = IUriRuntimeClass_get_AbsoluteUri( uri, &str ))) return hr;
    hr = media_source_create( NULL, WindowsGetStringRawBuffer( str, NULL ), result );
    WindowsDeleteString( str );
    return hr;
}

static const struct IMediaSourceStaticsVtbl statics_vtbl =
{
    statics_QueryInterface,
    statics_AddRef,
    statics_Release,
    /* IInspectable methods */
    statics_GetIids,
    statics_GetRuntimeClassName,
    statics_GetTrustLevel,
    /* IMediaSourceStatics methods */
    statics_CreateFromAdaptiveMediaSource,
    statics_CreateFromMediaStreamSource,
    statics_CreateFromMseStreamSource,
    statics_CreateFromIMediaSource,
    statics_CreateFromStorageFile,
    statics_CreateFromStream,
    statics_CreateFromStreamReference,
    statics_CreateFromUri,
};

static struct media_source_statics media_source_statics =
{
    {&factory_vtbl},
    {&statics_vtbl},
    1,
};

IActivationFactory *media_source_factory = &media_source_statics.IActivationFactory_iface;
