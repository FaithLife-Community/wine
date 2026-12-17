/* WinRT Windows.Media.Playback.MediaPlayer Implementation
 *
 * Copyright (C) 2025 Mohamad Al-Jaf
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
#include "mfapi.h"
#include "mfidl.h"
#include "mfmediaengine.h"

#include "initguid.h"
#include "private.h"

#include <math.h>

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(mediaplayer);

/* Attribute key for the media engine event queued to our serial work queue. */
static const GUID event_key = {0x2c3a8f51,0x6b4e,0x4d9a,{0x9e,0x51,0x0a,0x3c,0x6f,0x1d,0x27,0x84}};

enum player_event
{
    EVENT_MEDIA_OPENED,
    EVENT_MEDIA_ENDED,
    EVENT_MEDIA_FAILED,
    EVENT_CURRENT_STATE_CHANGED,
    EVENT_VOLUME_CHANGED,
    EVENT_SEEK_COMPLETED,
    EVENT_BUFFERING_STARTED,
    EVENT_BUFFERING_ENDED,
    EVENT_IS_MUTED_CHANGED,
    EVENT_SOURCE_CHANGED,
    EVENT_RATE_CHANGED,
    EVENT_MARKER_REACHED,
    EVENT_PLAYER_COUNT,
};

enum session_event
{
    SESSION_PLAYBACK_STATE_CHANGED,
    SESSION_PLAYBACK_RATE_CHANGED,
    SESSION_SEEK_COMPLETED,
    SESSION_BUFFERING_STARTED,
    SESSION_BUFFERING_ENDED,
    SESSION_BUFFERING_PROGRESS_CHANGED,
    SESSION_DOWNLOAD_PROGRESS_CHANGED,
    SESSION_NATURAL_DURATION_CHANGED,
    SESSION_POSITION_CHANGED,
    SESSION_NATURAL_VIDEO_SIZE_CHANGED,
    SESSION_EVENT_COUNT,
};

enum command
{
    COMMAND_PLAY,
    COMMAND_PAUSE,
    COMMAND_NEXT,
    COMMAND_PREVIOUS,
    COMMAND_FAST_FORWARD,
    COMMAND_REWIND,
    COMMAND_SHUFFLE,
    COMMAND_AUTO_REPEAT_MODE,
    COMMAND_POSITION,
    COMMAND_RATE,
    COMMAND_COUNT,
};

struct command_behavior
{
    IMediaPlaybackCommandManagerCommandBehavior IMediaPlaybackCommandManagerCommandBehavior_iface;
    struct media_player *player;
    MediaCommandEnablingRule rule;
    struct list enabled_changed;
};

struct media_player
{
    IMediaPlayer IMediaPlayer_iface;
    IMediaPlayer2 IMediaPlayer2_iface;
    IMediaPlayer3 IMediaPlayer3_iface;
    IMediaPlayerSource2 IMediaPlayerSource2_iface;
    IClosable IClosable_iface;
    IMediaPlaybackSession IMediaPlaybackSession_iface;
    IMediaPlaybackCommandManager IMediaPlaybackCommandManager_iface;
    IMFMediaEngineNotify IMFMediaEngineNotify_iface;
    IMFAsyncCallback events_callback_iface;
    LONG ref;

    ISystemMediaTransportControls *controls;
    HWND window;

    CRITICAL_SECTION cs;
    IMFMediaEngineEx *engine;
    DWORD queue;
    IMediaPlaybackSource *source;
    MediaPlaybackState state;
    boolean opened;
    boolean auto_play;
    boolean is_looping;
    boolean muted;
    DOUBLE volume;
    DOUBLE rate;
    DOUBLE notified_rate;
    DOUBLE audio_balance;
    BOOL has_pending_position;
    TimeSpan pending_position;
    MediaPlayerAudioCategory audio_category;
    MediaPlayerAudioDeviceType audio_device_type;
    boolean real_time_playback;

    struct list player_events[EVENT_PLAYER_COUNT];
    struct list session_events[SESSION_EVENT_COUNT];

    boolean commands_enabled;
    struct command_behavior behaviors[COMMAND_COUNT];
    struct list command_events[COMMAND_COUNT];
};

static inline struct media_player *impl_from_IMediaPlayer( IMediaPlayer *iface )
{
    return CONTAINING_RECORD( iface, struct media_player, IMediaPlayer_iface );
}

static HRESULT WINAPI media_player_QueryInterface( IMediaPlayer *iface, REFIID iid, void **out )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IInspectable ) ||
        IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaPlayer ))
        *out = &impl->IMediaPlayer_iface;
    else if (IsEqualGUID( iid, &IID_IMediaPlayer2 ))
        *out = &impl->IMediaPlayer2_iface;
    else if (IsEqualGUID( iid, &IID_IMediaPlayer3 ))
        *out = &impl->IMediaPlayer3_iface;
    else if (IsEqualGUID( iid, &IID_IMediaPlayerSource2 ))
        *out = &impl->IMediaPlayerSource2_iface;
    else if (IsEqualGUID( iid, &IID_IClosable ))
        *out = &impl->IClosable_iface;
    else
    {
        FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
        *out = NULL;
        return E_NOINTERFACE;
    }

    IInspectable_AddRef( (IInspectable *)*out );
    return S_OK;
}

static ULONG WINAPI media_player_AddRef( IMediaPlayer *iface )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static void media_player_shutdown( struct media_player *impl )
{
    IMFMediaEngineEx *engine;
    IMediaPlaybackSource *source;

    EnterCriticalSection( &impl->cs );
    engine = impl->engine;
    impl->engine = NULL;
    source = impl->source;
    impl->source = NULL;
    impl->opened = FALSE;
    impl->state = MediaPlaybackState_None;
    LeaveCriticalSection( &impl->cs );

    if (engine)
    {
        IMFMediaEngineEx_Shutdown( engine );
        IMFMediaEngineEx_Release( engine );
    }
    if (source) IMediaPlaybackSource_Release( source );
}

static ULONG WINAPI media_player_Release( IMediaPlayer *iface )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    unsigned int i;

    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );

    if (!ref)
    {
        media_player_shutdown( impl );
        for (i = 0; i < EVENT_PLAYER_COUNT; i++) typed_event_handlers_clear( &impl->player_events[i] );
        for (i = 0; i < SESSION_EVENT_COUNT; i++) typed_event_handlers_clear( &impl->session_events[i] );
        for (i = 0; i < COMMAND_COUNT; i++)
        {
            typed_event_handlers_clear( &impl->command_events[i] );
            typed_event_handlers_clear( &impl->behaviors[i].enabled_changed );
        }
        if (impl->queue) MFUnlockWorkQueue( impl->queue );
        ISystemMediaTransportControls_Release( impl->controls );
        DestroyWindow( impl->window );
        impl->cs.DebugInfo->Spare[0] = 0;
        DeleteCriticalSection( &impl->cs );
        MFShutdown();
        free( impl );
    }
    return ref;
}

static HRESULT WINAPI media_player_GetIids( IMediaPlayer *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player_GetRuntimeClassName( IMediaPlayer *iface, HSTRING *class_name )
{
    TRACE( "iface %p, class_name %p.\n", iface, class_name );
    return WindowsCreateString( RuntimeClass_Windows_Media_Playback_MediaPlayer,
                                wcslen( RuntimeClass_Windows_Media_Playback_MediaPlayer ), class_name );
}

static HRESULT WINAPI media_player_GetTrustLevel( IMediaPlayer *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

/* Media engine times are in seconds, WinRT time spans in 100 ns units. */
static TimeSpan timespan_from_seconds( double seconds )
{
    TimeSpan span = {0};
    if (isfinite( seconds ) && seconds > 0) span.Duration = seconds * 10000000.0 + 0.5;
    return span;
}

static double seconds_from_timespan( TimeSpan span )
{
    return span.Duration / 10000000.0;
}

static IMFMediaEngineEx *media_player_get_engine( struct media_player *impl )
{
    IMFMediaEngineEx *engine;

    EnterCriticalSection( &impl->cs );
    if ((engine = impl->engine)) IMFMediaEngineEx_AddRef( engine );
    LeaveCriticalSection( &impl->cs );
    return engine;
}

static void queue_event( struct media_player *impl, DWORD event, DWORD_PTR param1, DWORD param2 );

static HRESULT WINAPI media_player_get_AutoPlay( IMediaPlayer *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->auto_play;
    return S_OK;
}

static HRESULT WINAPI media_player_put_AutoPlay( IMediaPlayer *iface, boolean value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    HRESULT hr = S_OK;

    TRACE( "iface %p, value %d.\n", iface, value );

    impl->auto_play = value;
    if ((engine = media_player_get_engine( impl )))
    {
        hr = IMFMediaEngineEx_SetAutoPlay( engine, value );
        IMFMediaEngineEx_Release( engine );
    }
    return hr;
}

static HRESULT media_player_get_position( struct media_player *impl, TimeSpan *value )
{
    IMFMediaEngineEx *engine;

    if (!value) return E_POINTER;

    EnterCriticalSection( &impl->cs );
    if (impl->has_pending_position)
    {
        *value = impl->pending_position;
        LeaveCriticalSection( &impl->cs );
        return S_OK;
    }
    LeaveCriticalSection( &impl->cs );

    value->Duration = 0;
    if ((engine = media_player_get_engine( impl )))
    {
        *value = timespan_from_seconds( IMFMediaEngineEx_GetCurrentTime( engine ) );
        IMFMediaEngineEx_Release( engine );
    }
    return S_OK;
}

static HRESULT media_player_set_position( struct media_player *impl, TimeSpan value )
{
    IMFMediaEngineEx *engine;
    HRESULT hr = S_OK;

    EnterCriticalSection( &impl->cs );
    if (!impl->opened)
    {
        /* Seeking needs the media to be open: do it when it is. */
        impl->has_pending_position = TRUE;
        impl->pending_position = value;
        LeaveCriticalSection( &impl->cs );
        return S_OK;
    }
    LeaveCriticalSection( &impl->cs );

    if ((engine = media_player_get_engine( impl )))
    {
        hr = IMFMediaEngineEx_SetCurrentTime( engine, seconds_from_timespan( value ) );
        IMFMediaEngineEx_Release( engine );
    }
    return hr;
}

static HRESULT media_player_get_duration( struct media_player *impl, TimeSpan *value )
{
    IMFMediaEngineEx *engine;

    if (!value) return E_POINTER;
    value->Duration = 0;
    if ((engine = media_player_get_engine( impl )))
    {
        *value = timespan_from_seconds( IMFMediaEngineEx_GetDuration( engine ) );
        IMFMediaEngineEx_Release( engine );
    }
    return S_OK;
}

static BOOL media_player_can_seek( struct media_player *impl )
{
    IMFMediaEngineEx *engine;
    DWORD caps = 0;

    if ((engine = media_player_get_engine( impl )))
    {
        if (FAILED(IMFMediaEngineEx_GetResourceCharacteristics( engine, &caps ))) caps = 0;
        IMFMediaEngineEx_Release( engine );
    }
    return !!(caps & MFMEDIASOURCE_CAN_SEEK);
}

static HRESULT media_player_set_rate( struct media_player *impl, DOUBLE value )
{
    IMFMediaEngineEx *engine;
    HRESULT hr = S_OK;

    impl->rate = value;
    if ((engine = media_player_get_engine( impl )))
    {
        IMFMediaEngineEx_SetDefaultPlaybackRate( engine, value );
        hr = IMFMediaEngineEx_SetPlaybackRate( engine, value );
        IMFMediaEngineEx_Release( engine );
    }
    return hr;
}

static HRESULT WINAPI media_player_get_NaturalDuration( IMediaPlayer *iface, TimeSpan *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    return media_player_get_duration( impl_from_IMediaPlayer( iface ), value );
}

static HRESULT WINAPI media_player_get_Position( IMediaPlayer *iface, TimeSpan *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    return media_player_get_position( impl_from_IMediaPlayer( iface ), value );
}

static HRESULT WINAPI media_player_put_Position( IMediaPlayer *iface, TimeSpan value )
{
    TRACE( "iface %p, value %I64d.\n", iface, value.Duration );
    return media_player_set_position( impl_from_IMediaPlayer( iface ), value );
}

static HRESULT WINAPI media_player_get_BufferingProgress( IMediaPlayer *iface, DOUBLE *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = 1.0;
    return S_OK;
}

static HRESULT WINAPI media_player_get_CurrentState( IMediaPlayer *iface, MediaPlayerState *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );

    TRACE( "iface %p, value %p.\n", iface, value );

    if (!value) return E_POINTER;
    switch (impl->state)
    {
    case MediaPlaybackState_Opening: *value = MediaPlayerState_Opening; break;
    case MediaPlaybackState_Buffering: *value = MediaPlayerState_Buffering; break;
    case MediaPlaybackState_Playing: *value = MediaPlayerState_Playing; break;
    case MediaPlaybackState_Paused: *value = MediaPlayerState_Paused; break;
    default: *value = MediaPlayerState_Closed; break;
    }
    return S_OK;
}

static HRESULT WINAPI media_player_get_CanSeek( IMediaPlayer *iface, boolean *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = media_player_can_seek( impl_from_IMediaPlayer( iface ) );
    return S_OK;
}

static HRESULT WINAPI media_player_get_CanPause( IMediaPlayer *iface, boolean *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = TRUE;
    return S_OK;
}

static HRESULT WINAPI media_player_get_IsLoopingEnabled( IMediaPlayer *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->is_looping;
    return S_OK;
}

static HRESULT WINAPI media_player_put_IsLoopingEnabled( IMediaPlayer *iface, boolean value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    HRESULT hr = S_OK;

    TRACE( "iface %p, value %d.\n", iface, value );

    impl->is_looping = value;
    if ((engine = media_player_get_engine( impl )))
    {
        hr = IMFMediaEngineEx_SetLoop( engine, value );
        IMFMediaEngineEx_Release( engine );
    }
    return hr;
}

static HRESULT WINAPI media_player_get_IsProtected( IMediaPlayer *iface, boolean *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = FALSE;
    return S_OK;
}

static HRESULT WINAPI media_player_get_IsMuted( IMediaPlayer *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->muted;
    return S_OK;
}

static HRESULT WINAPI media_player_put_IsMuted( IMediaPlayer *iface, boolean value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    HRESULT hr = S_OK;

    TRACE( "iface %p, value %d.\n", iface, value );

    if (impl->muted == value) return S_OK;
    impl->muted = value;
    if ((engine = media_player_get_engine( impl )))
    {
        hr = IMFMediaEngineEx_SetMuted( engine, value );
        IMFMediaEngineEx_Release( engine );
    }
    queue_event( impl, EVENT_IS_MUTED_CHANGED + 0x10000, 0, 0 );
    return hr;
}

static HRESULT WINAPI media_player_get_PlaybackRate( IMediaPlayer *iface, DOUBLE *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->rate;
    return S_OK;
}

static HRESULT WINAPI media_player_put_PlaybackRate( IMediaPlayer *iface, DOUBLE value )
{
    TRACE( "iface %p, value %lf.\n", iface, value );
    return media_player_set_rate( impl_from_IMediaPlayer( iface ), value );
}

static HRESULT WINAPI media_player_get_Volume( IMediaPlayer *iface, DOUBLE *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->volume;
    return S_OK;
}

static HRESULT WINAPI media_player_put_Volume( IMediaPlayer *iface, DOUBLE value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    HRESULT hr = S_OK;

    TRACE( "iface %p, value %lf.\n", iface, value );

    impl->volume = min( max( value, 0.0 ), 1.0 );
    if ((engine = media_player_get_engine( impl )))
    {
        hr = IMFMediaEngineEx_SetVolume( engine, impl->volume );
        IMFMediaEngineEx_Release( engine );
    }
    return hr;
}

static HRESULT WINAPI media_player_get_PlaybackMediaMarkers( IMediaPlayer *iface, IPlaybackMediaMarkerSequence **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

#define DEFINE_PLAYER_EVENT( name, handler_type, event )                                                           \
    static HRESULT WINAPI media_player_add_##name( IMediaPlayer *iface, handler_type *handler,                      \
                                                   EventRegistrationToken *token )                                 \
    {                                                                                                              \
        struct media_player *impl = impl_from_IMediaPlayer( iface );                                               \
        TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );                                       \
        if (!handler) return E_INVALIDARG;                                                                         \
        return typed_event_handlers_append( &impl->player_events[event],                                           \
                                            (ITypedEventHandler_IInspectable_IInspectable *)handler, token );      \
    }                                                                                                              \
    static HRESULT WINAPI media_player_remove_##name( IMediaPlayer *iface, EventRegistrationToken token )          \
    {                                                                                                              \
        struct media_player *impl = impl_from_IMediaPlayer( iface );                                               \
        TRACE( "iface %p, token %#I64x.\n", iface, token.value );                                                  \
        return typed_event_handlers_remove( &impl->player_events[event], &token );                                 \
    }

DEFINE_PLAYER_EVENT( MediaOpened, ITypedEventHandler_MediaPlayer_IInspectable, EVENT_MEDIA_OPENED )
DEFINE_PLAYER_EVENT( MediaEnded, ITypedEventHandler_MediaPlayer_IInspectable, EVENT_MEDIA_ENDED )
DEFINE_PLAYER_EVENT( MediaFailed, ITypedEventHandler_MediaPlayer_MediaPlayerFailedEventArgs, EVENT_MEDIA_FAILED )
DEFINE_PLAYER_EVENT( CurrentStateChanged, ITypedEventHandler_MediaPlayer_IInspectable, EVENT_CURRENT_STATE_CHANGED )
DEFINE_PLAYER_EVENT( PlaybackMediaMarkerReached, ITypedEventHandler_MediaPlayer_PlaybackMediaMarkerReachedEventArgs, EVENT_MARKER_REACHED )
DEFINE_PLAYER_EVENT( MediaPlayerRateChanged, ITypedEventHandler_MediaPlayer_MediaPlayerRateChangedEventArgs, EVENT_RATE_CHANGED )
DEFINE_PLAYER_EVENT( VolumeChanged, ITypedEventHandler_MediaPlayer_IInspectable, EVENT_VOLUME_CHANGED )
DEFINE_PLAYER_EVENT( SeekCompleted, ITypedEventHandler_MediaPlayer_IInspectable, EVENT_SEEK_COMPLETED )
DEFINE_PLAYER_EVENT( BufferingStarted, ITypedEventHandler_MediaPlayer_IInspectable, EVENT_BUFFERING_STARTED )
DEFINE_PLAYER_EVENT( BufferingEnded, ITypedEventHandler_MediaPlayer_IInspectable, EVENT_BUFFERING_ENDED )

static HRESULT WINAPI media_player_Play( IMediaPlayer *iface )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    HRESULT hr = S_OK;

    TRACE( "iface %p.\n", iface );

    if ((engine = media_player_get_engine( impl )))
    {
        hr = IMFMediaEngineEx_Play( engine );
        IMFMediaEngineEx_Release( engine );
    }
    return hr;
}

static HRESULT WINAPI media_player_Pause( IMediaPlayer *iface )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMFMediaEngineEx *engine;
    HRESULT hr = S_OK;

    TRACE( "iface %p.\n", iface );

    if ((engine = media_player_get_engine( impl )))
    {
        hr = IMFMediaEngineEx_Pause( engine );
        IMFMediaEngineEx_Release( engine );
    }
    return hr;
}

static HRESULT media_player_set_source( struct media_player *impl, IMediaPlaybackSource *source );

static HRESULT WINAPI media_player_SetUriSource( IMediaPlayer *iface, IUriRuntimeClass *value )
{
    struct media_player *impl = impl_from_IMediaPlayer( iface );
    IMediaPlaybackSource *source;
    IMediaSource2 *media_source;
    IMediaSourceStatics *statics;
    HRESULT hr;

    TRACE( "iface %p, value %p.\n", iface, value );

    if (!value) return media_player_set_source( impl, NULL );

    if (FAILED(hr = IActivationFactory_QueryInterface( media_source_factory, &IID_IMediaSourceStatics, (void **)&statics )))
        return hr;
    hr = IMediaSourceStatics_CreateFromUri( statics, value, &media_source );
    IMediaSourceStatics_Release( statics );
    if (FAILED(hr)) return hr;

    hr = IMediaSource2_QueryInterface( media_source, &IID_IMediaPlaybackSource, (void **)&source );
    IMediaSource2_Release( media_source );
    if (FAILED(hr)) return hr;

    hr = media_player_set_source( impl, source );
    IMediaPlaybackSource_Release( source );
    return hr;
}

static const struct IMediaPlayerVtbl media_player_vtbl =
{
    /* IUnknown methods */
    media_player_QueryInterface,
    media_player_AddRef,
    media_player_Release,
    /* IInspectable methods */
    media_player_GetIids,
    media_player_GetRuntimeClassName,
    media_player_GetTrustLevel,
    /* IMediaPlayer methods */
    media_player_get_AutoPlay,
    media_player_put_AutoPlay,
    media_player_get_NaturalDuration,
    media_player_get_Position,
    media_player_put_Position,
    media_player_get_BufferingProgress,
    media_player_get_CurrentState,
    media_player_get_CanSeek,
    media_player_get_CanPause,
    media_player_get_IsLoopingEnabled,
    media_player_put_IsLoopingEnabled,
    media_player_get_IsProtected,
    media_player_get_IsMuted,
    media_player_put_IsMuted,
    media_player_get_PlaybackRate,
    media_player_put_PlaybackRate,
    media_player_get_Volume,
    media_player_put_Volume,
    media_player_get_PlaybackMediaMarkers,
    media_player_add_MediaOpened,
    media_player_remove_MediaOpened,
    media_player_add_MediaEnded,
    media_player_remove_MediaEnded,
    media_player_add_MediaFailed,
    media_player_remove_MediaFailed,
    media_player_add_CurrentStateChanged,
    media_player_remove_CurrentStateChanged,
    media_player_add_PlaybackMediaMarkerReached,
    media_player_remove_PlaybackMediaMarkerReached,
    media_player_add_MediaPlayerRateChanged,
    media_player_remove_MediaPlayerRateChanged,
    media_player_add_VolumeChanged,
    media_player_remove_VolumeChanged,
    media_player_add_SeekCompleted,
    media_player_remove_SeekCompleted,
    media_player_add_BufferingStarted,
    media_player_remove_BufferingStarted,
    media_player_add_BufferingEnded,
    media_player_remove_BufferingEnded,
    media_player_Play,
    media_player_Pause,
    media_player_SetUriSource,
};

DEFINE_IINSPECTABLE( media_player2, IMediaPlayer2, struct media_player, IMediaPlayer_iface )

static HRESULT WINAPI media_player2_get_SystemMediaTransportControls( IMediaPlayer2 *iface, ISystemMediaTransportControls **value )
{
    struct media_player *impl = impl_from_IMediaPlayer2( iface );

    TRACE( "iface %p, value %p\n", iface, value );

    *value = impl->controls;
    ISystemMediaTransportControls_AddRef( *value );
    return S_OK;
}

static HRESULT WINAPI media_player2_get_AudioCategory( IMediaPlayer2 *iface, MediaPlayerAudioCategory *value )
{
    struct media_player *impl = impl_from_IMediaPlayer2( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->audio_category;
    return S_OK;
}

static HRESULT WINAPI media_player2_put_AudioCategory( IMediaPlayer2 *iface, MediaPlayerAudioCategory value )
{
    struct media_player *impl = impl_from_IMediaPlayer2( iface );
    TRACE( "iface %p, value %d.\n", iface, value );
    impl->audio_category = value;
    return S_OK;
}

static HRESULT WINAPI media_player2_get_AudioDeviceType( IMediaPlayer2 *iface, MediaPlayerAudioDeviceType *value )
{
    struct media_player *impl = impl_from_IMediaPlayer2( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->audio_device_type;
    return S_OK;
}

static HRESULT WINAPI media_player2_put_AudioDeviceType( IMediaPlayer2 *iface, MediaPlayerAudioDeviceType value )
{
    struct media_player *impl = impl_from_IMediaPlayer2( iface );
    TRACE( "iface %p, value %d.\n", iface, value );
    impl->audio_device_type = value;
    return S_OK;
}

static const struct IMediaPlayer2Vtbl media_player2_vtbl =
{
    /* IUnknown methods */
    media_player2_QueryInterface,
    media_player2_AddRef,
    media_player2_Release,
    /* IInspectable methods */
    media_player2_GetIids,
    media_player2_GetRuntimeClassName,
    media_player2_GetTrustLevel,
    /* IMediaPlayer2 methods */
    media_player2_get_SystemMediaTransportControls,
    media_player2_get_AudioCategory,
    media_player2_put_AudioCategory,
    media_player2_get_AudioDeviceType,
    media_player2_put_AudioDeviceType,
};

DEFINE_IINSPECTABLE( media_player3, IMediaPlayer3, struct media_player, IMediaPlayer_iface )

static HRESULT WINAPI media_player3_add_IsMutedChanged( IMediaPlayer3 *iface, ITypedEventHandler_MediaPlayer_IInspectable *handler,
                                                        EventRegistrationToken *token )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );
    TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );
    if (!handler) return E_INVALIDARG;
    return typed_event_handlers_append( &impl->player_events[EVENT_IS_MUTED_CHANGED],
                                        (ITypedEventHandler_IInspectable_IInspectable *)handler, token );
}

static HRESULT WINAPI media_player3_remove_IsMutedChanged( IMediaPlayer3 *iface, EventRegistrationToken token )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );
    TRACE( "iface %p, token %#I64x.\n", iface, token.value );
    return typed_event_handlers_remove( &impl->player_events[EVENT_IS_MUTED_CHANGED], &token );
}

static HRESULT WINAPI media_player3_add_SourceChanged( IMediaPlayer3 *iface, ITypedEventHandler_MediaPlayer_IInspectable *handler,
                                                       EventRegistrationToken *token )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );
    TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );
    if (!handler) return E_INVALIDARG;
    return typed_event_handlers_append( &impl->player_events[EVENT_SOURCE_CHANGED],
                                        (ITypedEventHandler_IInspectable_IInspectable *)handler, token );
}

static HRESULT WINAPI media_player3_remove_SourceChanged( IMediaPlayer3 *iface, EventRegistrationToken token )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );
    TRACE( "iface %p, token %#I64x.\n", iface, token.value );
    return typed_event_handlers_remove( &impl->player_events[EVENT_SOURCE_CHANGED], &token );
}

static HRESULT WINAPI media_player3_get_AudioBalance( IMediaPlayer3 *iface, DOUBLE *value )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->audio_balance;
    return S_OK;
}

static HRESULT WINAPI media_player3_put_AudioBalance( IMediaPlayer3 *iface, DOUBLE value )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );
    IMFMediaEngineEx *engine;
    HRESULT hr = S_OK;

    TRACE( "iface %p, value %lf.\n", iface, value );

    impl->audio_balance = value;
    if ((engine = media_player_get_engine( impl )))
    {
        hr = IMFMediaEngineEx_SetBalance( engine, value );
        IMFMediaEngineEx_Release( engine );
    }
    return hr;
}

static HRESULT WINAPI media_player3_get_RealTimePlayback( IMediaPlayer3 *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->real_time_playback;
    return S_OK;
}

static HRESULT WINAPI media_player3_put_RealTimePlayback( IMediaPlayer3 *iface, boolean value )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );
    TRACE( "iface %p, value %d.\n", iface, value );
    impl->real_time_playback = value;
    return S_OK;
}

static HRESULT WINAPI media_player3_get_StereoscopicVideoRenderMode( IMediaPlayer3 *iface, StereoscopicVideoRenderMode *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = StereoscopicVideoRenderMode_Mono;
    return S_OK;
}

static HRESULT WINAPI media_player3_put_StereoscopicVideoRenderMode( IMediaPlayer3 *iface, StereoscopicVideoRenderMode value )
{
    FIXME( "iface %p, value %d stub!\n", iface, value );
    return S_OK;
}

static HRESULT WINAPI media_player3_get_BreakManager( IMediaPlayer3 *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_get_CommandManager( IMediaPlayer3 *iface, IMediaPlaybackCommandManager **value )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );

    TRACE( "iface %p, value %p.\n", iface, value );

    if (!value) return E_POINTER;
    *value = &impl->IMediaPlaybackCommandManager_iface;
    IMediaPlaybackCommandManager_AddRef( *value );
    return S_OK;
}

static HRESULT WINAPI media_player3_get_AudioDevice( IMediaPlayer3 *iface, IDeviceInformation **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = NULL; /* the default device */
    return S_OK;
}

static HRESULT WINAPI media_player3_put_AudioDevice( IMediaPlayer3 *iface, IDeviceInformation *value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return S_OK;
}

static HRESULT WINAPI media_player3_get_TimelineController( IMediaPlayer3 *iface, IInspectable **value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = NULL;
    return S_OK;
}

static HRESULT WINAPI media_player3_put_TimelineController( IMediaPlayer3 *iface, IInspectable *value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_get_TimelineControllerPositionOffset( IMediaPlayer3 *iface, TimeSpan *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    value->Duration = 0;
    return S_OK;
}

static HRESULT WINAPI media_player3_put_TimelineControllerPositionOffset( IMediaPlayer3 *iface, TimeSpan value )
{
    FIXME( "iface %p, value %I64d stub!\n", iface, value.Duration );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_get_PlaybackSession( IMediaPlayer3 *iface, IMediaPlaybackSession **value )
{
    struct media_player *impl = impl_from_IMediaPlayer3( iface );

    TRACE( "iface %p, value %p.\n", iface, value );

    if (!value) return E_POINTER;
    *value = &impl->IMediaPlaybackSession_iface;
    IMediaPlaybackSession_AddRef( *value );
    return S_OK;
}

static HRESULT WINAPI media_player3_StepForwardOneFrame( IMediaPlayer3 *iface )
{
    FIXME( "iface %p stub!\n", iface );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_StepBackwardOneFrame( IMediaPlayer3 *iface )
{
    FIXME( "iface %p stub!\n", iface );
    return E_NOTIMPL;
}

static HRESULT WINAPI media_player3_GetAsCastingSource( IMediaPlayer3 *iface, IInspectable **value )
{
    FIXME( "iface %p, value %p stub!\n", iface, value );
    return E_NOTIMPL;
}

static const struct IMediaPlayer3Vtbl media_player3_vtbl =
{
    /* IUnknown methods */
    media_player3_QueryInterface,
    media_player3_AddRef,
    media_player3_Release,
    /* IInspectable methods */
    media_player3_GetIids,
    media_player3_GetRuntimeClassName,
    media_player3_GetTrustLevel,
    /* IMediaPlayer3 methods */
    media_player3_add_IsMutedChanged,
    media_player3_remove_IsMutedChanged,
    media_player3_add_SourceChanged,
    media_player3_remove_SourceChanged,
    media_player3_get_AudioBalance,
    media_player3_put_AudioBalance,
    media_player3_get_RealTimePlayback,
    media_player3_put_RealTimePlayback,
    media_player3_get_StereoscopicVideoRenderMode,
    media_player3_put_StereoscopicVideoRenderMode,
    media_player3_get_BreakManager,
    media_player3_get_CommandManager,
    media_player3_get_AudioDevice,
    media_player3_put_AudioDevice,
    media_player3_get_TimelineController,
    media_player3_put_TimelineController,
    media_player3_get_TimelineControllerPositionOffset,
    media_player3_put_TimelineControllerPositionOffset,
    media_player3_get_PlaybackSession,
    media_player3_StepForwardOneFrame,
    media_player3_StepBackwardOneFrame,
    media_player3_GetAsCastingSource,
};

DEFINE_IINSPECTABLE( media_player_source2, IMediaPlayerSource2, struct media_player, IMediaPlayer_iface )

static HRESULT WINAPI media_player_source2_get_Source( IMediaPlayerSource2 *iface, IMediaPlaybackSource **value )
{
    struct media_player *impl = impl_from_IMediaPlayerSource2( iface );

    TRACE( "iface %p, value %p.\n", iface, value );

    if (!value) return E_POINTER;
    EnterCriticalSection( &impl->cs );
    if ((*value = impl->source)) IMediaPlaybackSource_AddRef( *value );
    LeaveCriticalSection( &impl->cs );
    return S_OK;
}

static HRESULT media_player_set_source( struct media_player *impl, IMediaPlaybackSource *source )
{
    IMediaPlaybackSource *old_source;
    IMFMediaEngineEx *engine;
    IMFByteStream *stream = NULL;
    BSTR url = NULL;
    HRESULT hr;

    if (source && FAILED(hr = media_source_get_stream( source, &stream, &url )))
        return hr;

    EnterCriticalSection( &impl->cs );
    old_source = impl->source;
    if ((impl->source = source)) IMediaPlaybackSource_AddRef( source );
    impl->opened = FALSE;
    impl->has_pending_position = FALSE;
    engine = impl->engine;
    if (engine) IMFMediaEngineEx_AddRef( engine );
    LeaveCriticalSection( &impl->cs );

    if (old_source) IMediaPlaybackSource_Release( old_source );

    hr = S_OK;
    if (engine)
    {
        if (!source)
            hr = IMFMediaEngineEx_SetSource( engine, NULL );
        else if (stream)
        {
            /* The URL only names the stream; the source resolver also goes by its content type. */
            if (!url) url = SysAllocString( L"stream" );
            hr = IMFMediaEngineEx_SetSourceFromByteStream( engine, stream, url );
        }
        else
            hr = IMFMediaEngineEx_SetSource( engine, url );
        IMFMediaEngineEx_Release( engine );
    }

    if (stream) IMFByteStream_Release( stream );
    SysFreeString( url );

    queue_event( impl, EVENT_SOURCE_CHANGED + 0x10000, 0, 0 );
    return hr;
}

static HRESULT WINAPI media_player_source2_put_Source( IMediaPlayerSource2 *iface, IMediaPlaybackSource *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    return media_player_set_source( impl_from_IMediaPlayerSource2( iface ), value );
}

static const struct IMediaPlayerSource2Vtbl media_player_source2_vtbl =
{
    /* IUnknown methods */
    media_player_source2_QueryInterface,
    media_player_source2_AddRef,
    media_player_source2_Release,
    /* IInspectable methods */
    media_player_source2_GetIids,
    media_player_source2_GetRuntimeClassName,
    media_player_source2_GetTrustLevel,
    /* IMediaPlayerSource2 methods */
    media_player_source2_get_Source,
    media_player_source2_put_Source,
};

DEFINE_IINSPECTABLE( media_player_closable, IClosable, struct media_player, IMediaPlayer_iface )

static HRESULT WINAPI media_player_closable_Close( IClosable *iface )
{
    struct media_player *impl = impl_from_IClosable( iface );

    TRACE( "iface %p.\n", iface );

    media_player_shutdown( impl );
    return S_OK;
}

static const struct IClosableVtbl media_player_closable_vtbl =
{
    /* IUnknown methods */
    media_player_closable_QueryInterface,
    media_player_closable_AddRef,
    media_player_closable_Release,
    /* IInspectable methods */
    media_player_closable_GetIids,
    media_player_closable_GetRuntimeClassName,
    media_player_closable_GetTrustLevel,
    /* IClosable methods */
    media_player_closable_Close,
};

/* MediaPlaybackSession shares the player's reference count; it has its own identity. */
static inline struct media_player *impl_from_IMediaPlaybackSession( IMediaPlaybackSession *iface )
{
    return CONTAINING_RECORD( iface, struct media_player, IMediaPlaybackSession_iface );
}

static HRESULT WINAPI session_QueryInterface( IMediaPlaybackSession *iface, REFIID iid, void **out )
{
    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IInspectable ) ||
        IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaPlaybackSession ))
    {
        *out = iface;
        IMediaPlaybackSession_AddRef( iface );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI session_AddRef( IMediaPlaybackSession *iface )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return IMediaPlayer_AddRef( &impl->IMediaPlayer_iface );
}

static ULONG WINAPI session_Release( IMediaPlaybackSession *iface )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    return IMediaPlayer_Release( &impl->IMediaPlayer_iface );
}

static HRESULT WINAPI session_GetIids( IMediaPlaybackSession *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI session_GetRuntimeClassName( IMediaPlaybackSession *iface, HSTRING *class_name )
{
    TRACE( "iface %p, class_name %p.\n", iface, class_name );
    return WindowsCreateString( RuntimeClass_Windows_Media_Playback_MediaPlaybackSession,
                                wcslen( RuntimeClass_Windows_Media_Playback_MediaPlaybackSession ), class_name );
}

static HRESULT WINAPI session_GetTrustLevel( IMediaPlaybackSession *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

#define DEFINE_SESSION_EVENT( name, event )                                                                        \
    static HRESULT WINAPI session_add_##name( IMediaPlaybackSession *iface,                                        \
                                              ITypedEventHandler_MediaPlaybackSession_IInspectable *handler,       \
                                              EventRegistrationToken *token )                                      \
    {                                                                                                              \
        struct media_player *impl = impl_from_IMediaPlaybackSession( iface );                                      \
        TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );                                       \
        if (!handler) return E_INVALIDARG;                                                                         \
        return typed_event_handlers_append( &impl->session_events[event],                                          \
                                            (ITypedEventHandler_IInspectable_IInspectable *)handler, token );      \
    }                                                                                                              \
    static HRESULT WINAPI session_remove_##name( IMediaPlaybackSession *iface, EventRegistrationToken token )      \
    {                                                                                                              \
        struct media_player *impl = impl_from_IMediaPlaybackSession( iface );                                      \
        TRACE( "iface %p, token %#I64x.\n", iface, token.value );                                                  \
        return typed_event_handlers_remove( &impl->session_events[event], &token );                                \
    }

DEFINE_SESSION_EVENT( PlaybackStateChanged, SESSION_PLAYBACK_STATE_CHANGED )
DEFINE_SESSION_EVENT( PlaybackRateChanged, SESSION_PLAYBACK_RATE_CHANGED )
DEFINE_SESSION_EVENT( SeekCompleted, SESSION_SEEK_COMPLETED )
DEFINE_SESSION_EVENT( BufferingStarted, SESSION_BUFFERING_STARTED )
DEFINE_SESSION_EVENT( BufferingEnded, SESSION_BUFFERING_ENDED )
DEFINE_SESSION_EVENT( BufferingProgressChanged, SESSION_BUFFERING_PROGRESS_CHANGED )
DEFINE_SESSION_EVENT( DownloadProgressChanged, SESSION_DOWNLOAD_PROGRESS_CHANGED )
DEFINE_SESSION_EVENT( NaturalDurationChanged, SESSION_NATURAL_DURATION_CHANGED )
DEFINE_SESSION_EVENT( PositionChanged, SESSION_POSITION_CHANGED )
DEFINE_SESSION_EVENT( NaturalVideoSizeChanged, SESSION_NATURAL_VIDEO_SIZE_CHANGED )

static HRESULT WINAPI session_get_MediaPlayer( IMediaPlaybackSession *iface, IMediaPlayer **value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = &impl->IMediaPlayer_iface;
    IMediaPlayer_AddRef( *value );
    return S_OK;
}

static HRESULT WINAPI session_get_NaturalDuration( IMediaPlaybackSession *iface, TimeSpan *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    return media_player_get_duration( impl_from_IMediaPlaybackSession( iface ), value );
}

static HRESULT WINAPI session_get_Position( IMediaPlaybackSession *iface, TimeSpan *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    return media_player_get_position( impl_from_IMediaPlaybackSession( iface ), value );
}

static HRESULT WINAPI session_put_Position( IMediaPlaybackSession *iface, TimeSpan value )
{
    TRACE( "iface %p, value %I64d.\n", iface, value.Duration );
    return media_player_set_position( impl_from_IMediaPlaybackSession( iface ), value );
}

static HRESULT WINAPI session_get_PlaybackState( IMediaPlaybackSession *iface, MediaPlaybackState *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->state;
    return S_OK;
}

static HRESULT WINAPI session_get_CanSeek( IMediaPlaybackSession *iface, boolean *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = media_player_can_seek( impl_from_IMediaPlaybackSession( iface ) );
    return S_OK;
}

static HRESULT WINAPI session_get_CanPause( IMediaPlaybackSession *iface, boolean *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = TRUE;
    return S_OK;
}

static HRESULT WINAPI session_get_IsProtected( IMediaPlaybackSession *iface, boolean *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = FALSE;
    return S_OK;
}

static HRESULT WINAPI session_get_PlaybackRate( IMediaPlaybackSession *iface, DOUBLE *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackSession( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->rate;
    return S_OK;
}

static HRESULT WINAPI session_put_PlaybackRate( IMediaPlaybackSession *iface, DOUBLE value )
{
    TRACE( "iface %p, value %lf.\n", iface, value );
    return media_player_set_rate( impl_from_IMediaPlaybackSession( iface ), value );
}

static HRESULT WINAPI session_get_BufferingProgress( IMediaPlaybackSession *iface, DOUBLE *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = 1.0;
    return S_OK;
}

static HRESULT WINAPI session_get_DownloadProgress( IMediaPlaybackSession *iface, DOUBLE *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = 1.0;
    return S_OK;
}

static HRESULT WINAPI session_get_NaturalVideoHeight( IMediaPlaybackSession *iface, UINT32 *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = 0;
    return S_OK;
}

static HRESULT WINAPI session_get_NaturalVideoWidth( IMediaPlaybackSession *iface, UINT32 *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = 0;
    return S_OK;
}

static HRESULT WINAPI session_get_NormalizedSourceRect( IMediaPlaybackSession *iface, Rect *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    value->X = value->Y = 0.0f;
    value->Width = value->Height = 1.0f;
    return S_OK;
}

static HRESULT WINAPI session_put_NormalizedSourceRect( IMediaPlaybackSession *iface, Rect value )
{
    FIXME( "iface %p stub!\n", iface );
    return S_OK;
}

static HRESULT WINAPI session_get_StereoscopicVideoPackingMode( IMediaPlaybackSession *iface, StereoscopicVideoPackingMode *value )
{
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = StereoscopicVideoPackingMode_None;
    return S_OK;
}

static HRESULT WINAPI session_put_StereoscopicVideoPackingMode( IMediaPlaybackSession *iface, StereoscopicVideoPackingMode value )
{
    FIXME( "iface %p, value %d stub!\n", iface, value );
    return S_OK;
}

static const struct IMediaPlaybackSessionVtbl session_vtbl =
{
    /* IUnknown methods */
    session_QueryInterface,
    session_AddRef,
    session_Release,
    /* IInspectable methods */
    session_GetIids,
    session_GetRuntimeClassName,
    session_GetTrustLevel,
    /* IMediaPlaybackSession methods */
    session_add_PlaybackStateChanged,
    session_remove_PlaybackStateChanged,
    session_add_PlaybackRateChanged,
    session_remove_PlaybackRateChanged,
    session_add_SeekCompleted,
    session_remove_SeekCompleted,
    session_add_BufferingStarted,
    session_remove_BufferingStarted,
    session_add_BufferingEnded,
    session_remove_BufferingEnded,
    session_add_BufferingProgressChanged,
    session_remove_BufferingProgressChanged,
    session_add_DownloadProgressChanged,
    session_remove_DownloadProgressChanged,
    session_add_NaturalDurationChanged,
    session_remove_NaturalDurationChanged,
    session_add_PositionChanged,
    session_remove_PositionChanged,
    session_add_NaturalVideoSizeChanged,
    session_remove_NaturalVideoSizeChanged,
    session_get_MediaPlayer,
    session_get_NaturalDuration,
    session_get_Position,
    session_put_Position,
    session_get_PlaybackState,
    session_get_CanSeek,
    session_get_CanPause,
    session_get_IsProtected,
    session_get_PlaybackRate,
    session_put_PlaybackRate,
    session_get_BufferingProgress,
    session_get_DownloadProgress,
    session_get_NaturalVideoHeight,
    session_get_NaturalVideoWidth,
    session_get_NormalizedSourceRect,
    session_put_NormalizedSourceRect,
    session_get_StereoscopicVideoPackingMode,
    session_put_StereoscopicVideoPackingMode,
};

/* MediaPlaybackCommandManager and its command behaviors share the player's reference count. */
static inline struct media_player *impl_from_IMediaPlaybackCommandManager( IMediaPlaybackCommandManager *iface )
{
    return CONTAINING_RECORD( iface, struct media_player, IMediaPlaybackCommandManager_iface );
}

static HRESULT WINAPI command_manager_QueryInterface( IMediaPlaybackCommandManager *iface, REFIID iid, void **out )
{
    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IInspectable ) ||
        IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaPlaybackCommandManager ))
    {
        *out = iface;
        IMediaPlaybackCommandManager_AddRef( iface );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI command_manager_AddRef( IMediaPlaybackCommandManager *iface )
{
    struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );
    return IMediaPlayer_AddRef( &impl->IMediaPlayer_iface );
}

static ULONG WINAPI command_manager_Release( IMediaPlaybackCommandManager *iface )
{
    struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );
    return IMediaPlayer_Release( &impl->IMediaPlayer_iface );
}

static HRESULT WINAPI command_manager_GetIids( IMediaPlaybackCommandManager *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_GetRuntimeClassName( IMediaPlaybackCommandManager *iface, HSTRING *class_name )
{
    return WindowsCreateString( RuntimeClass_Windows_Media_Playback_MediaPlaybackCommandManager,
                                wcslen( RuntimeClass_Windows_Media_Playback_MediaPlaybackCommandManager ), class_name );
}

static HRESULT WINAPI command_manager_GetTrustLevel( IMediaPlaybackCommandManager *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI command_manager_get_IsEnabled( IMediaPlaybackCommandManager *iface, boolean *value )
{
    struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->commands_enabled;
    return S_OK;
}

static HRESULT WINAPI command_manager_put_IsEnabled( IMediaPlaybackCommandManager *iface, boolean value )
{
    struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );
    TRACE( "iface %p, value %d.\n", iface, value );
    impl->commands_enabled = value;
    return S_OK;
}

static HRESULT WINAPI command_manager_get_MediaPlayer( IMediaPlaybackCommandManager *iface, IMediaPlayer **value )
{
    struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = &impl->IMediaPlayer_iface;
    IMediaPlayer_AddRef( *value );
    return S_OK;
}

#define DEFINE_COMMAND( name, command )                                                                            \
    static HRESULT WINAPI command_manager_get_##name##Behavior( IMediaPlaybackCommandManager *iface,                \
                                                                IMediaPlaybackCommandManagerCommandBehavior **value ) \
    {                                                                                                              \
        struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );                               \
        TRACE( "iface %p, value %p.\n", iface, value );                                                            \
        if (!value) return E_POINTER;                                                                              \
        *value = &impl->behaviors[command].IMediaPlaybackCommandManagerCommandBehavior_iface;                      \
        IMediaPlaybackCommandManagerCommandBehavior_AddRef( *value );                                              \
        return S_OK;                                                                                               \
    }                                                                                                              \
    static HRESULT WINAPI command_manager_add_##name##Received( IMediaPlaybackCommandManager *iface,                \
            ITypedEventHandler_MediaPlaybackCommandManager_IInspectable *handler, EventRegistrationToken *token )  \
    {                                                                                                              \
        struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );                               \
        TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );                                       \
        if (!handler) return E_INVALIDARG;                                                                         \
        return typed_event_handlers_append( &impl->command_events[command],                                        \
                                            (ITypedEventHandler_IInspectable_IInspectable *)handler, token );      \
    }                                                                                                              \
    static HRESULT WINAPI command_manager_remove_##name##Received( IMediaPlaybackCommandManager *iface,            \
                                                                   EventRegistrationToken token )                  \
    {                                                                                                              \
        struct media_player *impl = impl_from_IMediaPlaybackCommandManager( iface );                               \
        TRACE( "iface %p, token %#I64x.\n", iface, token.value );                                                  \
        return typed_event_handlers_remove( &impl->command_events[command], &token );                              \
    }

DEFINE_COMMAND( Play, COMMAND_PLAY )
DEFINE_COMMAND( Pause, COMMAND_PAUSE )
DEFINE_COMMAND( Next, COMMAND_NEXT )
DEFINE_COMMAND( Previous, COMMAND_PREVIOUS )
DEFINE_COMMAND( FastForward, COMMAND_FAST_FORWARD )
DEFINE_COMMAND( Rewind, COMMAND_REWIND )
DEFINE_COMMAND( Shuffle, COMMAND_SHUFFLE )
DEFINE_COMMAND( AutoRepeatMode, COMMAND_AUTO_REPEAT_MODE )
DEFINE_COMMAND( Position, COMMAND_POSITION )
DEFINE_COMMAND( Rate, COMMAND_RATE )

static const struct IMediaPlaybackCommandManagerVtbl command_manager_vtbl =
{
    /* IUnknown methods */
    command_manager_QueryInterface,
    command_manager_AddRef,
    command_manager_Release,
    /* IInspectable methods */
    command_manager_GetIids,
    command_manager_GetRuntimeClassName,
    command_manager_GetTrustLevel,
    /* IMediaPlaybackCommandManager methods */
    command_manager_get_IsEnabled,
    command_manager_put_IsEnabled,
    command_manager_get_MediaPlayer,
    command_manager_get_PlayBehavior,
    command_manager_get_PauseBehavior,
    command_manager_get_NextBehavior,
    command_manager_get_PreviousBehavior,
    command_manager_get_FastForwardBehavior,
    command_manager_get_RewindBehavior,
    command_manager_get_ShuffleBehavior,
    command_manager_get_AutoRepeatModeBehavior,
    command_manager_get_PositionBehavior,
    command_manager_get_RateBehavior,
    command_manager_add_PlayReceived,
    command_manager_remove_PlayReceived,
    command_manager_add_PauseReceived,
    command_manager_remove_PauseReceived,
    command_manager_add_NextReceived,
    command_manager_remove_NextReceived,
    command_manager_add_PreviousReceived,
    command_manager_remove_PreviousReceived,
    command_manager_add_FastForwardReceived,
    command_manager_remove_FastForwardReceived,
    command_manager_add_RewindReceived,
    command_manager_remove_RewindReceived,
    command_manager_add_ShuffleReceived,
    command_manager_remove_ShuffleReceived,
    command_manager_add_AutoRepeatModeReceived,
    command_manager_remove_AutoRepeatModeReceived,
    command_manager_add_PositionReceived,
    command_manager_remove_PositionReceived,
    command_manager_add_RateReceived,
    command_manager_remove_RateReceived,
};

static inline struct command_behavior *impl_from_IMediaPlaybackCommandManagerCommandBehavior( IMediaPlaybackCommandManagerCommandBehavior *iface )
{
    return CONTAINING_RECORD( iface, struct command_behavior, IMediaPlaybackCommandManagerCommandBehavior_iface );
}

static HRESULT WINAPI behavior_QueryInterface( IMediaPlaybackCommandManagerCommandBehavior *iface, REFIID iid, void **out )
{
    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IInspectable ) ||
        IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaPlaybackCommandManagerCommandBehavior ))
    {
        *out = iface;
        IMediaPlaybackCommandManagerCommandBehavior_AddRef( iface );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI behavior_AddRef( IMediaPlaybackCommandManagerCommandBehavior *iface )
{
    struct command_behavior *impl = impl_from_IMediaPlaybackCommandManagerCommandBehavior( iface );
    return IMediaPlayer_AddRef( &impl->player->IMediaPlayer_iface );
}

static ULONG WINAPI behavior_Release( IMediaPlaybackCommandManagerCommandBehavior *iface )
{
    struct command_behavior *impl = impl_from_IMediaPlaybackCommandManagerCommandBehavior( iface );
    return IMediaPlayer_Release( &impl->player->IMediaPlayer_iface );
}

static HRESULT WINAPI behavior_GetIids( IMediaPlaybackCommandManagerCommandBehavior *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI behavior_GetRuntimeClassName( IMediaPlaybackCommandManagerCommandBehavior *iface, HSTRING *class_name )
{
    return WindowsCreateString( RuntimeClass_Windows_Media_Playback_MediaPlaybackCommandManagerCommandBehavior,
                                wcslen( RuntimeClass_Windows_Media_Playback_MediaPlaybackCommandManagerCommandBehavior ), class_name );
}

static HRESULT WINAPI behavior_GetTrustLevel( IMediaPlaybackCommandManagerCommandBehavior *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI behavior_get_CommandManager( IMediaPlaybackCommandManagerCommandBehavior *iface, IMediaPlaybackCommandManager **value )
{
    struct command_behavior *impl = impl_from_IMediaPlaybackCommandManagerCommandBehavior( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = &impl->player->IMediaPlaybackCommandManager_iface;
    IMediaPlaybackCommandManager_AddRef( *value );
    return S_OK;
}

static HRESULT WINAPI behavior_get_IsEnabled( IMediaPlaybackCommandManagerCommandBehavior *iface, boolean *value )
{
    struct command_behavior *impl = impl_from_IMediaPlaybackCommandManagerCommandBehavior( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->rule != MediaCommandEnablingRule_Never;
    return S_OK;
}

static HRESULT WINAPI behavior_get_EnablingRule( IMediaPlaybackCommandManagerCommandBehavior *iface, MediaCommandEnablingRule *value )
{
    struct command_behavior *impl = impl_from_IMediaPlaybackCommandManagerCommandBehavior( iface );
    TRACE( "iface %p, value %p.\n", iface, value );
    if (!value) return E_POINTER;
    *value = impl->rule;
    return S_OK;
}

static HRESULT WINAPI behavior_put_EnablingRule( IMediaPlaybackCommandManagerCommandBehavior *iface, MediaCommandEnablingRule value )
{
    struct command_behavior *impl = impl_from_IMediaPlaybackCommandManagerCommandBehavior( iface );
    TRACE( "iface %p, value %d.\n", iface, value );
    impl->rule = value;
    return S_OK;
}

static HRESULT WINAPI behavior_add_IsEnabledChanged( IMediaPlaybackCommandManagerCommandBehavior *iface,
        ITypedEventHandler_MediaPlaybackCommandManagerCommandBehavior_IInspectable *handler, EventRegistrationToken *token )
{
    struct command_behavior *impl = impl_from_IMediaPlaybackCommandManagerCommandBehavior( iface );
    TRACE( "iface %p, handler %p, token %p.\n", iface, handler, token );
    if (!handler) return E_INVALIDARG;
    return typed_event_handlers_append( &impl->enabled_changed, (ITypedEventHandler_IInspectable_IInspectable *)handler, token );
}

static HRESULT WINAPI behavior_remove_IsEnabledChanged( IMediaPlaybackCommandManagerCommandBehavior *iface, EventRegistrationToken token )
{
    struct command_behavior *impl = impl_from_IMediaPlaybackCommandManagerCommandBehavior( iface );
    TRACE( "iface %p, token %#I64x.\n", iface, token.value );
    return typed_event_handlers_remove( &impl->enabled_changed, &token );
}

static const struct IMediaPlaybackCommandManagerCommandBehaviorVtbl behavior_vtbl =
{
    /* IUnknown methods */
    behavior_QueryInterface,
    behavior_AddRef,
    behavior_Release,
    /* IInspectable methods */
    behavior_GetIids,
    behavior_GetRuntimeClassName,
    behavior_GetTrustLevel,
    /* IMediaPlaybackCommandManagerCommandBehavior methods */
    behavior_get_CommandManager,
    behavior_get_IsEnabled,
    behavior_get_EnablingRule,
    behavior_put_EnablingRule,
    behavior_add_IsEnabledChanged,
    behavior_remove_IsEnabledChanged,
};

struct failed_event_args
{
    IMediaPlayerFailedEventArgs IMediaPlayerFailedEventArgs_iface;
    LONG ref;
    MediaPlayerError error;
    HRESULT code;
};

static inline struct failed_event_args *impl_from_IMediaPlayerFailedEventArgs( IMediaPlayerFailedEventArgs *iface )
{
    return CONTAINING_RECORD( iface, struct failed_event_args, IMediaPlayerFailedEventArgs_iface );
}

static HRESULT WINAPI failed_args_QueryInterface( IMediaPlayerFailedEventArgs *iface, REFIID iid, void **out )
{
    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IInspectable ) ||
        IsEqualGUID( iid, &IID_IAgileObject ) ||
        IsEqualGUID( iid, &IID_IMediaPlayerFailedEventArgs ))
    {
        *out = iface;
        IMediaPlayerFailedEventArgs_AddRef( iface );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI failed_args_AddRef( IMediaPlayerFailedEventArgs *iface )
{
    struct failed_event_args *impl = impl_from_IMediaPlayerFailedEventArgs( iface );
    return InterlockedIncrement( &impl->ref );
}

static ULONG WINAPI failed_args_Release( IMediaPlayerFailedEventArgs *iface )
{
    struct failed_event_args *impl = impl_from_IMediaPlayerFailedEventArgs( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    if (!ref) free( impl );
    return ref;
}

static HRESULT WINAPI failed_args_GetIids( IMediaPlayerFailedEventArgs *iface, ULONG *iid_count, IID **iids )
{
    FIXME( "iface %p, iid_count %p, iids %p stub!\n", iface, iid_count, iids );
    return E_NOTIMPL;
}

static HRESULT WINAPI failed_args_GetRuntimeClassName( IMediaPlayerFailedEventArgs *iface, HSTRING *class_name )
{
    return WindowsCreateString( RuntimeClass_Windows_Media_Playback_MediaPlayerFailedEventArgs,
                                wcslen( RuntimeClass_Windows_Media_Playback_MediaPlayerFailedEventArgs ), class_name );
}

static HRESULT WINAPI failed_args_GetTrustLevel( IMediaPlayerFailedEventArgs *iface, TrustLevel *trust_level )
{
    FIXME( "iface %p, trust_level %p stub!\n", iface, trust_level );
    return E_NOTIMPL;
}

static HRESULT WINAPI failed_args_get_Error( IMediaPlayerFailedEventArgs *iface, MediaPlayerError *value )
{
    *value = impl_from_IMediaPlayerFailedEventArgs( iface )->error;
    return S_OK;
}

static HRESULT WINAPI failed_args_get_ExtendedErrorCode( IMediaPlayerFailedEventArgs *iface, HRESULT *value )
{
    *value = impl_from_IMediaPlayerFailedEventArgs( iface )->code;
    return S_OK;
}

static HRESULT WINAPI failed_args_get_ErrorMessage( IMediaPlayerFailedEventArgs *iface, HSTRING *value )
{
    *value = NULL;
    return S_OK;
}

static const struct IMediaPlayerFailedEventArgsVtbl failed_args_vtbl =
{
    failed_args_QueryInterface,
    failed_args_AddRef,
    failed_args_Release,
    failed_args_GetIids,
    failed_args_GetRuntimeClassName,
    failed_args_GetTrustLevel,
    failed_args_get_Error,
    failed_args_get_ExtendedErrorCode,
    failed_args_get_ErrorMessage,
};

static void notify_player( struct media_player *impl, enum player_event event, IInspectable *args )
{
    typed_event_handlers_notify( &impl->player_events[event], (IInspectable *)&impl->IMediaPlayer_iface, args );
}

static void notify_session( struct media_player *impl, enum session_event event )
{
    typed_event_handlers_notify( &impl->session_events[event], (IInspectable *)&impl->IMediaPlaybackSession_iface, NULL );
}

static void set_state( struct media_player *impl, MediaPlaybackState state )
{
    if (impl->state == state) return;
    TRACE( "%p, state %d -> %d.\n", impl, impl->state, state );
    impl->state = state;
    notify_session( impl, SESSION_PLAYBACK_STATE_CHANGED );
    notify_player( impl, EVENT_CURRENT_STATE_CHANGED, NULL );
}

static void media_failed( struct media_player *impl )
{
    struct failed_event_args *args;
    IMFMediaEngineEx *engine;
    IMFMediaError *error;
    HRESULT code = E_FAIL;
    USHORT error_code = 0;

    if ((engine = media_player_get_engine( impl )))
    {
        if (SUCCEEDED(IMFMediaEngineEx_GetError( engine, &error )) && error)
        {
            error_code = IMFMediaError_GetErrorCode( error );
            code = IMFMediaError_GetExtendedErrorCode( error );
            IMFMediaError_Release( error );
        }
        IMFMediaEngineEx_Release( engine );
    }
    WARN( "%p, media error %u, hr %#lx.\n", impl, error_code, code );

    set_state( impl, MediaPlaybackState_None );

    if (!(args = calloc( 1, sizeof(*args) ))) return;
    args->IMediaPlayerFailedEventArgs_iface.lpVtbl = &failed_args_vtbl;
    args->ref = 1;
    args->code = code;
    switch (error_code)
    {
    case MF_MEDIA_ENGINE_ERR_ABORTED: args->error = MediaPlayerError_Aborted; break;
    case MF_MEDIA_ENGINE_ERR_NETWORK: args->error = MediaPlayerError_NetworkError; break;
    case MF_MEDIA_ENGINE_ERR_DECODE: args->error = MediaPlayerError_DecodingError; break;
    case MF_MEDIA_ENGINE_ERR_SRC_NOT_SUPPORTED: args->error = MediaPlayerError_SourceNotSupported; break;
    default: args->error = MediaPlayerError_Unknown; break;
    }
    notify_player( impl, EVENT_MEDIA_FAILED, (IInspectable *)&args->IMediaPlayerFailedEventArgs_iface );
    IMediaPlayerFailedEventArgs_Release( &args->IMediaPlayerFailedEventArgs_iface );
}

static void media_opened( struct media_player *impl )
{
    IMFMediaEngineEx *engine;
    TimeSpan position;
    BOOL seek;

    EnterCriticalSection( &impl->cs );
    impl->opened = TRUE;
    seek = impl->has_pending_position && impl->pending_position.Duration;
    position = impl->pending_position;
    if (!seek) impl->has_pending_position = FALSE;
    LeaveCriticalSection( &impl->cs );

    /* Position keeps returning the requested start until the seek to it has completed. */
    if (seek && (engine = media_player_get_engine( impl )))
    {
        if (FAILED(IMFMediaEngineEx_SetCurrentTime( engine, seconds_from_timespan( position ) )))
            impl->has_pending_position = FALSE;
        IMFMediaEngineEx_Release( engine );
    }

    notify_session( impl, SESSION_NATURAL_DURATION_CHANGED );
    notify_player( impl, EVENT_MEDIA_OPENED, NULL );
}

/* Media engine events, on our serial queue so handlers never run under the engine's lock. */
static void handle_engine_event( struct media_player *impl, DWORD event )
{
    TRACE( "%p, event %lu.\n", impl, event );

    switch (event)
    {
    case MF_MEDIA_ENGINE_EVENT_LOADSTART:
        set_state( impl, MediaPlaybackState_Opening );
        break;
    case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
        media_opened( impl );
        if (impl->state == MediaPlaybackState_Opening) set_state( impl, MediaPlaybackState_Paused );
        break;
    case MF_MEDIA_ENGINE_EVENT_DURATIONCHANGE:
        notify_session( impl, SESSION_NATURAL_DURATION_CHANGED );
        break;
    case MF_MEDIA_ENGINE_EVENT_PLAYING:
        set_state( impl, MediaPlaybackState_Playing );
        break;
    case MF_MEDIA_ENGINE_EVENT_PAUSE:
        set_state( impl, MediaPlaybackState_Paused );
        break;
    case MF_MEDIA_ENGINE_EVENT_WAITING:
        if (impl->opened) set_state( impl, MediaPlaybackState_Buffering );
        break;
    case MF_MEDIA_ENGINE_EVENT_BUFFERINGSTARTED:
        notify_session( impl, SESSION_BUFFERING_STARTED );
        notify_player( impl, EVENT_BUFFERING_STARTED, NULL );
        break;
    case MF_MEDIA_ENGINE_EVENT_BUFFERINGENDED:
        notify_session( impl, SESSION_BUFFERING_ENDED );
        notify_player( impl, EVENT_BUFFERING_ENDED, NULL );
        break;
    case MF_MEDIA_ENGINE_EVENT_ENDED:
        set_state( impl, MediaPlaybackState_Paused );
        notify_player( impl, EVENT_MEDIA_ENDED, NULL );
        break;
    case MF_MEDIA_ENGINE_EVENT_ERROR:
        media_failed( impl );
        break;
    case MF_MEDIA_ENGINE_EVENT_SEEKED:
        EnterCriticalSection( &impl->cs );
        impl->has_pending_position = FALSE;
        LeaveCriticalSection( &impl->cs );
        notify_session( impl, SESSION_SEEK_COMPLETED );
        notify_player( impl, EVENT_SEEK_COMPLETED, NULL );
        notify_session( impl, SESSION_POSITION_CHANGED );
        break;
    case MF_MEDIA_ENGINE_EVENT_RATECHANGE:
        /* The engine reports the default and the current rate separately. */
        if (impl->notified_rate == impl->rate) break;
        impl->notified_rate = impl->rate;
        notify_session( impl, SESSION_PLAYBACK_RATE_CHANGED );
        break;
    case MF_MEDIA_ENGINE_EVENT_VOLUMECHANGE:
        notify_player( impl, EVENT_VOLUME_CHANGED, NULL );
        break;
    case EVENT_IS_MUTED_CHANGED + 0x10000:
        notify_player( impl, EVENT_IS_MUTED_CHANGED, NULL );
        break;
    case EVENT_SOURCE_CHANGED + 0x10000:
        notify_player( impl, EVENT_SOURCE_CHANGED, NULL );
        break;
    }
}

static inline struct media_player *impl_from_events_callback( IMFAsyncCallback *iface )
{
    return CONTAINING_RECORD( iface, struct media_player, events_callback_iface );
}

static HRESULT WINAPI events_callback_QueryInterface( IMFAsyncCallback *iface, REFIID riid, void **obj )
{
    if (IsEqualIID( riid, &IID_IMFAsyncCallback ) || IsEqualIID( riid, &IID_IUnknown ))
    {
        *obj = iface;
        IMFAsyncCallback_AddRef( iface );
        return S_OK;
    }

    *obj = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI events_callback_AddRef( IMFAsyncCallback *iface )
{
    struct media_player *impl = impl_from_events_callback( iface );
    return IMediaPlayer_AddRef( &impl->IMediaPlayer_iface );
}

static ULONG WINAPI events_callback_Release( IMFAsyncCallback *iface )
{
    struct media_player *impl = impl_from_events_callback( iface );
    return IMediaPlayer_Release( &impl->IMediaPlayer_iface );
}

static HRESULT WINAPI events_callback_GetParameters( IMFAsyncCallback *iface, DWORD *flags, DWORD *queue )
{
    return E_NOTIMPL;
}

static HRESULT WINAPI events_callback_Invoke( IMFAsyncCallback *iface, IMFAsyncResult *result )
{
    struct media_player *impl = impl_from_events_callback( iface );
    IUnknown *state;
    IMFAttributes *attributes;
    UINT32 event;

    if (FAILED(IMFAsyncResult_GetState( result, &state ))) return S_OK;
    if (SUCCEEDED(IUnknown_QueryInterface( state, &IID_IMFAttributes, (void **)&attributes )))
    {
        if (SUCCEEDED(IMFAttributes_GetUINT32( attributes, &event_key, &event )))
            handle_engine_event( impl, event );
        IMFAttributes_Release( attributes );
    }
    IUnknown_Release( state );
    return S_OK;
}

static const IMFAsyncCallbackVtbl events_callback_vtbl =
{
    events_callback_QueryInterface,
    events_callback_AddRef,
    events_callback_Release,
    events_callback_GetParameters,
    events_callback_Invoke,
};

static void queue_event( struct media_player *impl, DWORD event, DWORD_PTR param1, DWORD param2 )
{
    IMFAttributes *attributes;

    if (FAILED(MFCreateAttributes( &attributes, 1 ))) return;
    IMFAttributes_SetUINT32( attributes, &event_key, event );
    if (FAILED(MFPutWorkItem( impl->queue, &impl->events_callback_iface, (IUnknown *)attributes )))
        WARN( "Failed to queue event %lu.\n", event );
    IMFAttributes_Release( attributes );
}

static inline struct media_player *impl_from_IMFMediaEngineNotify( IMFMediaEngineNotify *iface )
{
    return CONTAINING_RECORD( iface, struct media_player, IMFMediaEngineNotify_iface );
}

static HRESULT WINAPI engine_notify_QueryInterface( IMFMediaEngineNotify *iface, REFIID riid, void **obj )
{
    if (IsEqualIID( riid, &IID_IMFMediaEngineNotify ) || IsEqualIID( riid, &IID_IUnknown ))
    {
        *obj = iface;
        IMFMediaEngineNotify_AddRef( iface );
        return S_OK;
    }

    *obj = NULL;
    return E_NOINTERFACE;
}

/* The engine holds its callback; don't let that keep the player alive. */
static ULONG WINAPI engine_notify_AddRef( IMFMediaEngineNotify *iface )
{
    return 2;
}

static ULONG WINAPI engine_notify_Release( IMFMediaEngineNotify *iface )
{
    return 1;
}

static HRESULT WINAPI engine_notify_EventNotify( IMFMediaEngineNotify *iface, DWORD event, DWORD_PTR param1, DWORD param2 )
{
    struct media_player *impl = impl_from_IMFMediaEngineNotify( iface );

    TRACE( "%p, event %lu, param1 %#Ix, param2 %#lx.\n", iface, event, param1, param2 );

    switch (event)
    {
    case MF_MEDIA_ENGINE_EVENT_LOADSTART:
    case MF_MEDIA_ENGINE_EVENT_LOADEDMETADATA:
    case MF_MEDIA_ENGINE_EVENT_DURATIONCHANGE:
    case MF_MEDIA_ENGINE_EVENT_PLAYING:
    case MF_MEDIA_ENGINE_EVENT_PAUSE:
    case MF_MEDIA_ENGINE_EVENT_WAITING:
    case MF_MEDIA_ENGINE_EVENT_BUFFERINGSTARTED:
    case MF_MEDIA_ENGINE_EVENT_BUFFERINGENDED:
    case MF_MEDIA_ENGINE_EVENT_ENDED:
    case MF_MEDIA_ENGINE_EVENT_ERROR:
    case MF_MEDIA_ENGINE_EVENT_SEEKED:
    case MF_MEDIA_ENGINE_EVENT_RATECHANGE:
    case MF_MEDIA_ENGINE_EVENT_VOLUMECHANGE:
        queue_event( impl, event, param1, param2 );
        break;
    }
    return S_OK;
}

static const IMFMediaEngineNotifyVtbl engine_notify_vtbl =
{
    engine_notify_QueryInterface,
    engine_notify_AddRef,
    engine_notify_Release,
    engine_notify_EventNotify,
};

static HRESULT create_media_engine( struct media_player *impl )
{
    IMFMediaEngineClassFactory *factory;
    IMFAttributes *attributes;
    IMFMediaEngine *engine;
    HRESULT hr;

    if (FAILED(hr = CoCreateInstance( &CLSID_MFMediaEngineClassFactory, NULL, CLSCTX_INPROC_SERVER,
                                      &IID_IMFMediaEngineClassFactory, (void **)&factory )))
        return hr;

    if (SUCCEEDED(hr = MFCreateAttributes( &attributes, 1 )))
    {
        IMFAttributes_SetUnknown( attributes, &MF_MEDIA_ENGINE_CALLBACK, (IUnknown *)&impl->IMFMediaEngineNotify_iface );
        hr = IMFMediaEngineClassFactory_CreateInstance( factory, 0, attributes, &engine );
        IMFAttributes_Release( attributes );
    }
    IMFMediaEngineClassFactory_Release( factory );
    if (FAILED(hr)) return hr;

    hr = IMFMediaEngine_QueryInterface( engine, &IID_IMFMediaEngineEx, (void **)&impl->engine );
    IMFMediaEngine_Release( engine );
    if (FAILED(hr)) return hr;

    IMFMediaEngineEx_SetAutoPlay( impl->engine, impl->auto_play );
    IMFMediaEngineEx_SetVolume( impl->engine, impl->volume );
    IMFMediaEngineEx_SetPreload( impl->engine, MF_MEDIA_ENGINE_PRELOAD_AUTOMATIC );
    return S_OK;
}

struct media_player_statics
{
    IActivationFactory IActivationFactory_iface;
    LONG ref;
};

static inline struct media_player_statics *impl_from_IActivationFactory( IActivationFactory *iface )
{
    return CONTAINING_RECORD( iface, struct media_player_statics, IActivationFactory_iface );
}

static HRESULT WINAPI factory_QueryInterface( IActivationFactory *iface, REFIID iid, void **out )
{
    struct media_player_statics *impl = impl_from_IActivationFactory( iface );

    TRACE( "iface %p, iid %s, out %p.\n", iface, debugstr_guid( iid ), out );

    if (IsEqualGUID( iid, &IID_IUnknown ) ||
        IsEqualGUID( iid, &IID_IInspectable ) ||
        IsEqualGUID( iid, &IID_IActivationFactory ))
    {
        *out = &impl->IActivationFactory_iface;
        IInspectable_AddRef( *out );
        return S_OK;
    }

    FIXME( "%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid( iid ) );
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI factory_AddRef( IActivationFactory *iface )
{
    struct media_player_statics *impl = impl_from_IActivationFactory( iface );
    ULONG ref = InterlockedIncrement( &impl->ref );
    TRACE( "iface %p increasing refcount to %lu.\n", iface, ref );
    return ref;
}

static ULONG WINAPI factory_Release( IActivationFactory *iface )
{
    struct media_player_statics *impl = impl_from_IActivationFactory( iface );
    ULONG ref = InterlockedDecrement( &impl->ref );
    TRACE( "iface %p decreasing refcount to %lu.\n", iface, ref );
    return ref;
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

static HRESULT get_system_media_transport_controls( HWND *window, ISystemMediaTransportControls **controls )
{
    static const WCHAR *media_control_statics_name = L"Windows.Media.SystemMediaTransportControls";
    ISystemMediaTransportControlsInterop *media_control_interop_statics = NULL;
    IActivationFactory *factory = NULL;
    HSTRING str = NULL;
    HRESULT hr;
    HWND hwnd;

    FIXME( "shell integration not implemented.\n" );

    if (!(hwnd = CreateWindowExW( 0, L"static", NULL, WS_POPUP, 0, 0, 0, 0, NULL, NULL, GetModuleHandleW( NULL ), NULL ))) return HRESULT_FROM_WIN32( GetLastError() );

    if (FAILED(hr = WindowsCreateString( media_control_statics_name, wcslen( media_control_statics_name ), &str ))) goto done;
    if (SUCCEEDED(hr = RoGetActivationFactory( str, &IID_IActivationFactory, (void **)&factory )))
    {
        hr = IActivationFactory_QueryInterface( factory, &IID_ISystemMediaTransportControlsInterop, (void **)&media_control_interop_statics );
        IActivationFactory_Release( factory );
    }
    if (SUCCEEDED(hr))
    {
        hr = ISystemMediaTransportControlsInterop_GetForWindow( media_control_interop_statics, hwnd, &IID_ISystemMediaTransportControls, (void **)controls );
        ISystemMediaTransportControlsInterop_Release( media_control_interop_statics );
    }
    WindowsDeleteString( str );

done:
    if (FAILED(hr)) DestroyWindow( hwnd );
    else *window = hwnd;
    return hr;
}

static HRESULT WINAPI factory_ActivateInstance( IActivationFactory *iface, IInspectable **instance )
{
    struct media_player *impl;
    unsigned int i;
    HRESULT hr;

    TRACE( "iface %p, instance %p.\n", iface, instance );

    *instance = NULL;

    if (!(impl = calloc( 1, sizeof( *impl ) ))) return E_OUTOFMEMORY;
    if (FAILED(hr = get_system_media_transport_controls( &impl->window, &impl->controls )))
    {
        free( impl );
        return hr;
    }

    impl->IMediaPlayer_iface.lpVtbl = &media_player_vtbl;
    impl->IMediaPlayer2_iface.lpVtbl = &media_player2_vtbl;
    impl->IMediaPlayer3_iface.lpVtbl = &media_player3_vtbl;
    impl->IMediaPlayerSource2_iface.lpVtbl = &media_player_source2_vtbl;
    impl->IClosable_iface.lpVtbl = &media_player_closable_vtbl;
    impl->IMediaPlaybackSession_iface.lpVtbl = &session_vtbl;
    impl->IMediaPlaybackCommandManager_iface.lpVtbl = &command_manager_vtbl;
    impl->commands_enabled = TRUE;
    for (i = 0; i < COMMAND_COUNT; i++)
    {
        impl->behaviors[i].IMediaPlaybackCommandManagerCommandBehavior_iface.lpVtbl = &behavior_vtbl;
        impl->behaviors[i].player = impl;
        impl->behaviors[i].rule = MediaCommandEnablingRule_Auto;
        list_init( &impl->behaviors[i].enabled_changed );
        list_init( &impl->command_events[i] );
    }
    impl->IMFMediaEngineNotify_iface.lpVtbl = &engine_notify_vtbl;
    impl->events_callback_iface.lpVtbl = &events_callback_vtbl;
    impl->ref = 1;
    impl->auto_play = TRUE;
    impl->volume = 1.0;
    impl->rate = 1.0;
    impl->notified_rate = 1.0;
    impl->state = MediaPlaybackState_None;
    for (i = 0; i < EVENT_PLAYER_COUNT; i++) list_init( &impl->player_events[i] );
    for (i = 0; i < SESSION_EVENT_COUNT; i++) list_init( &impl->session_events[i] );
    InitializeCriticalSectionEx( &impl->cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO );
    impl->cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": media_player.cs");

    MFStartup( MF_VERSION, MFSTARTUP_FULL );
    if (FAILED(hr = MFAllocateSerialWorkQueue( MFASYNC_CALLBACK_QUEUE_MULTITHREADED, &impl->queue ))
            || FAILED(hr = create_media_engine( impl )))
    {
        WARN( "Failed to create the media engine, hr %#lx.\n", hr );
        IMediaPlayer_Release( &impl->IMediaPlayer_iface );
        return hr;
    }

    *instance = (IInspectable *)&impl->IMediaPlayer_iface;
    return S_OK;
}

static const struct IActivationFactoryVtbl factory_vtbl =
{
    /* IUnknown methods */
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

static struct media_player_statics media_player_statics =
{
    {&factory_vtbl},
    1,
};

static IActivationFactory *media_player_factory = &media_player_statics.IActivationFactory_iface;

HRESULT WINAPI DllGetClassObject( REFCLSID clsid, REFIID riid, void **out )
{
    FIXME( "clsid %s, riid %s, out %p stub!\n", debugstr_guid( clsid ), debugstr_guid( riid ), out );
    return CLASS_E_CLASSNOTAVAILABLE;
}

HRESULT WINAPI DllGetActivationFactory( HSTRING classid, IActivationFactory **factory )
{
    const WCHAR *buffer = WindowsGetStringRawBuffer( classid, NULL );

    TRACE( "class %s, factory %p.\n", debugstr_hstring( classid ), factory );

    *factory = NULL;

    if (!wcscmp( buffer, RuntimeClass_Windows_Media_Playback_MediaPlayer ))
        IActivationFactory_QueryInterface( media_player_factory, &IID_IActivationFactory, (void **)factory );
    if (!wcscmp( buffer, RuntimeClass_Windows_Media_Core_MediaSource ))
        IActivationFactory_QueryInterface( media_source_factory, &IID_IActivationFactory, (void **)factory );

    if (*factory) return S_OK;
    return CLASS_E_CLASSNOTAVAILABLE;
}
