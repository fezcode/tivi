// mediakeys_mac.m — macOS backend for mediakeys.h (see timp for the original).
// Uses MPRemoteCommandCenter (the sanctioned route since macOS 10.12.2): the
// system routes the keyboard transport keys / AirPods taps / Now Playing
// widget to whichever app registered handlers and reports a playback state —
// no Input Monitoring permission, and it coexists with other media apps
// exactly like the Windows low-level-hook approach. Compile with -fobjc-arc.
#ifdef __APPLE__

#import <MediaPlayer/MediaPlayer.h>
#include <stdatomic.h>
#include <math.h>
#include "mediakeys.h"

static _Atomic int g_action = MK_NONE;

void mediakeys_start(void *native_window) {
    (void)native_window;
    MPRemoteCommandCenter *c = [MPRemoteCommandCenter sharedCommandCenter];

    [c.togglePlayPauseCommand addTargetWithHandler:^(MPRemoteCommandEvent *e) {
        (void)e; atomic_store(&g_action, MK_PLAYPAUSE); return MPRemoteCommandHandlerStatusSuccess; }];
    [c.playCommand addTargetWithHandler:^(MPRemoteCommandEvent *e) {
        (void)e; atomic_store(&g_action, MK_PLAY); return MPRemoteCommandHandlerStatusSuccess; }];
    [c.pauseCommand addTargetWithHandler:^(MPRemoteCommandEvent *e) {
        (void)e; atomic_store(&g_action, MK_PAUSE); return MPRemoteCommandHandlerStatusSuccess; }];
    [c.stopCommand addTargetWithHandler:^(MPRemoteCommandEvent *e) {
        (void)e; atomic_store(&g_action, MK_STOP); return MPRemoteCommandHandlerStatusSuccess; }];
    [c.previousTrackCommand addTargetWithHandler:^(MPRemoteCommandEvent *e) {
        (void)e; atomic_store(&g_action, MK_PREV); return MPRemoteCommandHandlerStatusSuccess; }];
    [c.nextTrackCommand addTargetWithHandler:^(MPRemoteCommandEvent *e) {
        (void)e; atomic_store(&g_action, MK_NEXT); return MPRemoteCommandHandlerStatusSuccess; }];

    // The system only targets us with remote commands once we look like a
    // playing app, so report "playing" up front; main.c then keeps the real
    // title / state / timeline current through the setters below.
    MPNowPlayingInfoCenter *np = [MPNowPlayingInfoCenter defaultCenter];
    np.nowPlayingInfo = @{ MPMediaItemPropertyTitle : @"tivi" };
    np.playbackState = MPNowPlayingPlaybackStatePlaying;
}

void mediakeys_shutdown(void) {}

int mediakeys_poll(void) {
    return atomic_exchange(&g_action, MK_NONE);
}

// Now Playing details. MPNowPlayingInfoCenter is documented thread-safe; the
// timeline is pushed only when it drifts, since the widget extrapolates from
// the elapsed time + rate itself.
static double g_pushed_pos = -1e9, g_pushed_dur = -1;
static int    g_state = MK_PLAYING;

void mediakeys_now_playing(const char *title) {
    MPNowPlayingInfoCenter *np = [MPNowPlayingInfoCenter defaultCenter];
    if (!title || !*title) { np.nowPlayingInfo = nil; np.playbackState = MPNowPlayingPlaybackStateStopped; return; }
    NSString *t = [NSString stringWithUTF8String:title];
    np.nowPlayingInfo = @{ MPMediaItemPropertyTitle : (t ? t : @"tivi"),
                           MPNowPlayingInfoPropertyMediaType : @(MPNowPlayingInfoMediaTypeVideo) };
    g_pushed_pos = -1e9; g_pushed_dur = -1;
}

void mediakeys_set_state(int state) {
    if (state == g_state) return;
    g_state = state;
    MPNowPlayingInfoCenter *np = [MPNowPlayingInfoCenter defaultCenter];
    np.playbackState = state == MK_PLAYING ? MPNowPlayingPlaybackStatePlaying :
                       state == MK_PAUSED  ? MPNowPlayingPlaybackStatePaused  :
                                             MPNowPlayingPlaybackStateStopped;
    g_pushed_pos = -1e9;   // re-anchor the rate
}

void mediakeys_set_timeline(double position, double duration) {
    if (duration <= 0) return;
    // Where the widget thinks we are: last push + wall time since, if playing.
    static double pushed_at = 0;
    double now = CFAbsoluteTimeGetCurrent();
    double expect = g_pushed_pos + (g_state == MK_PLAYING ? now - pushed_at : 0);
    if (duration == g_pushed_dur && fabs(position - expect) < 1.5) return;   // a seek or drift re-pushes
    MPNowPlayingInfoCenter *np = [MPNowPlayingInfoCenter defaultCenter];
    NSMutableDictionary *info = [NSMutableDictionary dictionaryWithDictionary:(np.nowPlayingInfo ? np.nowPlayingInfo : @{})];
    info[MPMediaItemPropertyPlaybackDuration] = @(duration);
    info[MPNowPlayingInfoPropertyElapsedPlaybackTime] = @(position);
    info[MPNowPlayingInfoPropertyPlaybackRate] = @(g_state == MK_PLAYING ? 1.0 : 0.0);
    np.nowPlayingInfo = info;
    g_pushed_pos = position; g_pushed_dur = duration; pushed_at = now;
}

#endif // __APPLE__
