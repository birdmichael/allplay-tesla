#define _GNU_SOURCE
#include "settings.h"
#include "car_audio.h"
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static void render_size(AllPlaySettings *s, const char *name, int w, int h) {
    cairo_surface_t *out=cairo_image_surface_create(CAIRO_FORMAT_ARGB32,w,h);
    cairo_t *ctx=cairo_create(out);
    settings_draw(ctx,s,w,h);
    if (settings_home_visible(s)) {
        cairo_surface_flush(out);
        const uint32_t *pixels=(uint32_t *)cairo_image_surface_get_data(out);
        int stride=cairo_image_surface_get_stride(out)/4;
        for (int y=0;y<h;y++) for (int x=0;x<w;x++) {
            uint32_t pixel=pixels[y*stride+x];
            assert((pixel>>24)==255 && (pixel&0xffffff)!=0);
            if (y<4) assert((pixel&255)>=20 && pixel!=0xff161616);
        }
    }
    assert(cairo_status(ctx)==CAIRO_STATUS_SUCCESS);
    if (getenv("ALLPLAY_PREVIEW_DIR")) {
        char path[512];
        snprintf(path,sizeof path,"%s/%s.png",getenv("ALLPLAY_PREVIEW_DIR"),name);
        assert(cairo_surface_write_to_png(out,path)==CAIRO_STATUS_SUCCESS);
    }
    cairo_destroy(ctx);
    cairo_surface_destroy(out);
}

static void render(AllPlaySettings *s, const char *name) {
    render_size(s,name,1180,1020);
}

static void test_home(int fd) {
    AllPlaySettings s={.native=true,.status_page=true,.dark=true,.drive=fd,
                       .layout_flags=ALLPLAY_CONTROLS|ALLPLAY_CAN_EXPAND};
    assert(settings_home_visible(&s));
    render(&s,"home-night");
    assert(settings_hit(&s,1180,1020,87,103)==SETTINGS_EXPAND);
    assert(settings_hit(&s,1180,1020,87,917)==SETTINGS_OPEN);
    assert(settings_hit(&s,1180,1020,590,510)==SETTINGS_DISABLED);
    // Every dock entry is reachable both from the waiting page and
    // inside settings. No stale selection may survive a round trip.
    for (int i=0;i<PANEL_COUNT;i++) {
        SettingsAction tab=SETTINGS_TAB+i;
        assert(settings_hit(&s,1180,1020,87,210+99*i)==tab);
        assert(settings_hit(&s,1920,1040,157,220+99*i)==tab);
        assert(settings_hit(&s,1180,940,87,194+91*i)==tab);
        settings_activate(&s,tab);
        assert(s.open && s.quick && s.tab==(PanelPage)i);
        assert(settings_hit(&s,1180,1020,87,210+99*i)==tab);
        assert(settings_hit(&s,1180,1020,87,917)==SETTINGS_BACK);
        assert(settings_hit(&s,1180,940,87,845)==SETTINGS_BACK);
        assert(settings_hit(&s,1920,1040,157,927)==SETTINGS_BACK);
        settings_activate(&s,SETTINGS_BACK);
        assert(settings_home_visible(&s));
    }
    settings_activate(&s,SETTINGS_TAB+PANEL_ADVANCED);
    assert(settings_hit(&s,1180,1020,975,720+40)==SETTINGS_UPDATE);
    s.update.build=-1; // a stale snapshot must not survive until the next tick
    settings_activate(&s,SETTINGS_UPDATE);
    assert(s.update_open && s.update.build!=-1);
    s.update.flags=128|16|32|64|3;
    assert(settings_hit(&s,1180,1020,630,294+40)==SETTINGS_INSTALL);
    settings_activate(&s,SETTINGS_INSTALL);
    assert(s.update_confirm==SETTINGS_INSTALL);
    render(&s,"update-night");
    settings_activate(&s,SETTINGS_BACK);
    assert(!s.update_open && !s.update_confirm && s.quick);
    settings_activate(&s,SETTINGS_BACK);
    assert(settings_hit(&s,1180,1020,87,155)==SETTINGS_DISABLED);
    assert(settings_hit(&s,1180,1020,161,309)==SETTINGS_DISABLED);
    assert(settings_hit(&s,1920,1040,1030,826)==SETTINGS_PHONES);
    assert(settings_hit(&s,1180,940,660,776)==SETTINGS_PHONES);
    s.dark=false;
    render(&s,"home-day");
    s.layout_flags=ALLPLAY_CONTROLS|ALLPLAY_WIDE;
    render_size(&s,"wide-day",1920,1040);
    assert(settings_hit(&s,1920,1040,157,113)==SETTINGS_SHRINK);
    s.dark=true;
    render_size(&s,"wide-night",1920,1040);
    render_size(&s,"tall-night",1920,1080);
    assert(settings_hit(&s,1920,1040,157,927)==SETTINGS_OPEN);
    s.layout_flags=ALLPLAY_CONTROLS;
    assert(settings_hit(&s,1180,1020,87,103)==SETTINGS_DISABLED);
    s.live.paused=1;
    render(&s,"paused");
    assert(settings_hit(&s,1180,1020,660,816)==SETTINGS_RESUME);
    s.live.paused=0;
    s.live.stage=1;
    render(&s,"connecting");
    s.live.stage=3;
    render_size(&s,"error",1180,940);
    s.live.stage=0;
    s.devices_available=s.devices.ready=true;
    render(&s,"pair");
    SettingsAction phones=settings_hit(&s,1180,1020,660,816);
    assert(phones==SETTINGS_PHONES);
    settings_activate(&s,phones);
    assert(!settings_home_visible(&s) && s.open && s.quick && s.tab==PANEL_PHONES);
    settings_activate(&s,SETTINGS_BACK);
    assert(settings_home_visible(&s));
    // Repaint on a state transition but never on every status poll.
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    DriveStatus d={.stamp=now.tv_sec*1000+now.tv_nsec/1000000,.stage=1,.night=1};
    assert(pwrite(fd,&d,sizeof d,0)==sizeof d);
    assert(drive_tick(&s,false));
    s.next_status=0;
    d.cpu=20;
    assert(pwrite(fd,&d,sizeof d,0)==sizeof d && !drive_tick(&s,false));
    s.next_status=0;
    d.paused=1;
    assert(pwrite(fd,&d,sizeof d,0)==sizeof d && drive_tick(&s,false));
    assert(settings_hit(&s,1180,1020,660,816)==SETTINGS_RESUME);
    s.status_page=false;
    assert(!settings_home_visible(&s));
    s.status_page=true;
    s.drive=-1;
    assert(!settings_home_visible(&s));
}

int main(void) {
    // Fontconfig may create a cache when the preview uses external CJK fonts.
    // Keep the temporary HOME restricted to the preferences under test.
    assert(!setenv("XDG_CACHE_HOME","/tmp",0));
    char tmp[]="/tmp/drive-panel-XXXXXX";
    assert(mkdtemp(tmp) && !chdir(tmp) && !setenv("HOME",tmp,1));
    assert(!setenv("ALLPLAY_ROOTD_CAR_AUDIO","car-audio",1));
    int fd=memfd_create("panel-test",0);
    assert(fd>=3 && !ftruncate(fd,DRIVE_BYTES));
    char env[20];
    snprintf(env,sizeof env,"%d",fd);
    setenv(DRIVE_FD,env,1);
    AllPlaySettings s={.native=true,.layout_flags=ALLPLAY_CONTROLS|ALLPLAY_CAN_EXPAND};
    drive_init(&s);
    assert(s.drive==fd && s.wheel_mode==DRIVE_WHEEL_AUTO);
    test_home(fd);
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC,&t);
    DriveStatus d={.stamp=t.tv_sec*1000+t.tv_nsec/1000000,.night=1,.stage=2,.path=3,.fps=45,.cpu=21,.rss=54};
    d.connected_since=d.stamp;
    assert(pwrite(fd,&d,sizeof d,0)==sizeof d);
    assert(drive_tick(&s,false) && s.dark);
    settings_activate(&s,SETTINGS_OPEN);
    assert(s.quick && s.open && s.tab==PANEL_HOME);
    assert(s.fps_known && s.last_fps==45);
    d.fps=0;
    assert(pwrite(fd,&d,sizeof d,0)==sizeof d);
    s.next_status=0;
    drive_tick(&s,true);
    assert(s.last_fps==45 && s.live.fps==0);
    settings_activate(&s,SETTINGS_BACK);
    settings_activate(&s,SETTINGS_QUICK);
    assert(s.quick && s.open && s.tab==PANEL_HOME);
    s.prefs.cards=1;
    strcpy(s.live.cards.instruction,"前方右转进入测试路");
    s.live.cards.next_m=300;
    s.live.cards.remaining_m=4850;
    s.live.cards.remaining_s=540;
    strcpy(s.live.cards.title,"音乐标题示例");
    strcpy(s.live.cards.artist,"演出者示例");
    s.live.music=DRIVE_MUSIC_PLAYING;
    s.live.cards.duration_ms=210000;
    s.live.cards.elapsed_ms=75000;
    s.live.cards.playback=1;
    render(&s,"navigation");
    s.live.music=DRIVE_MUSIC_HELD;
    render(&s,"native-media");
    s.live.music=DRIVE_MUSIC_WAITING;
    render(&s,"waiting-for-player");
    s.live.music=DRIVE_MUSIC_UNAVAILABLE;
    render(&s,"player-unavailable");
    s.live.music=DRIVE_MUSIC_IDLE;
    s.live.cards=(DriveCards){0};
    s.devices_available = true;
    s.bluetooth.on = s.hotspot.on = true;
    s.radios.wifi = WIFI_READY;
    strcpy(s.devices.adapter,"02:00:00:AB:CD:01");
    s.devices.count=2;
    s.devices.items[0]=(PairedDevice){"02_00_00_00_00_01",DEVICE_ACTIVE|DEVICE_CONNECTED|DEVICE_IAP,"iPhone Air"};
    s.devices.items[1]=(PairedDevice){"02_00_00_00_00_02",DEVICE_IAP,"iPhone 16 Pro"};
    s.devices.items[1].flags|=DEVICE_MANUAL_ONLY;
    s.tab=PANEL_PHONES;
    assert(settings_hit(&s,1180,1020,640,531)==SETTINGS_AUTO_LINK);
    assert(settings_hit(&s,1180,1020,640,634)==SETTINGS_AUTO_LINK+1);
    s.tab=PANEL_HOME;
    strcpy(s.prefs.primary,s.devices.items[0].id);
    strcpy(s.prefs.adapter,s.devices.adapter);
    if (getenv("ALLPLAY_PREVIEW_DIR")) {
        static const char *names[]={"main","phones","sound","display","hotspot","advanced","diagnostic"};
        AllPlaySettings preview=s;
        preview.radios.hci=0;
        strcpy(preview.network.ifname,"wlan0");
        preview.restore_seconds=5;
        preview.prefs.phones[0].media=80;
        preview.prefs.phones[0].prompt=60;
        preview.car_audio.state=1;
        preview.live.music=DRIVE_MUSIC_PLAYING;
        preview.live.wheel_target=DRIVE_WHEEL_CARPLAY;
        for (int i=0;i<2;i++) {
            preview.dark=i;
            for (int tab=0;tab<PANEL_COUNT;tab++) {
                char name[64];
                snprintf(name,sizeof name,"%s-%s",names[tab],i?"night":"day");
                preview.tab=tab;
                preview.layout_flags=ALLPLAY_CONTROLS|ALLPLAY_CAN_EXPAND;
                render(&preview,name);
                preview.layout_flags=ALLPLAY_CONTROLS|ALLPLAY_WIDE;
                snprintf(name,sizeof name,"wide-%s-%s",names[tab],i?"night":"day");
                render_size(&preview,name,1920,1040);
            }
        }
    }
    render(&s,"quick-dark");
    int offset=(1020-940)/2;
    SettingsAction theme=settings_hit(&s,1180,1020,912,640+offset);
    assert(theme==SETTINGS_THEME+1);
    settings_activate(&s,theme);
    assert(s.prefs.theme==1 && !s.dark);
    render(&s,"quick-light");
    assert(settings_hit(&s,1180,1020,1050,518+offset)==SETTINGS_EXPAND);
    assert(settings_hit(&s,1180,1020,902,518+offset)==SETTINGS_DISABLED);
    s.layout_flags=ALLPLAY_CONTROLS;
    assert(settings_hit(&s,1180,1020,1050,518+offset)==SETTINGS_DISABLED);
    assert(settings_hit(&s,1920,1040,157,418)==SETTINGS_TAB+PANEL_SOUND);
    // Bug #5: missing car-audio snapshot reports unavailable (-1 -> SETTINGS_DISABLED).
    assert(s.car_audio.state==-1);
    assert(settings_confirmed_state(&s.car_audio)==TOGGLE_UNAVAILABLE);
    assert(!strcmp(settings_toggle_label(TOGGLE_UNAVAILABLE),"不可用"));
    assert(!strcmp(settings_toggle_label(TOGGLE_PENDING),"请稍候"));
    assert(settings_hit(&s,1180,1020,1040,400+offset)==SETTINGS_DISABLED);
    AllPlaySettings audio_panel={.native=true,.open=true,.quick=true,.drive=fd,.tab=PANEL_HOME};
    struct sockaddr_un addr={.sun_family=AF_UNIX,.sun_path="rootd.sock"};
    assert(!setenv("ALLPLAY_ROOTD_SOCK",addr.sun_path,1));
    assert(!setenv("ALLPLAY_ROOTD_STATE","radio.state",1));
    int daemon_fd=socket(AF_UNIX,SOCK_DGRAM,0);
    assert(daemon_fd>=0 && !bind(daemon_fd,(struct sockaddr*)&addr,sizeof addr));
    assert(car_audio_publish(NULL,false));
    settings_refresh(&audio_panel);
    assert(audio_panel.car_audio.state==0 && settings_confirmed_state(&audio_panel.car_audio)==TOGGLE_READY);
    assert(settings_hit(&audio_panel,1180,1020,1040,400+offset)==SETTINGS_CAR_AUDIO_ON);
    assert(car_audio_publish(NULL,true));
    audio_panel.next_refresh=0;
    settings_refresh(&audio_panel);
    assert(audio_panel.car_audio.state==1 && settings_hit(&audio_panel,1180,1020,1040,400+offset)==SETTINGS_CAR_AUDIO_OFF);
    // Bug #1: pending switch reports TOGGLE_PENDING ("请稍候"), not unavailable.
    audio_panel.car_audio.wait_until=999999999999LL;
    assert(settings_confirmed_state(&audio_panel.car_audio)==TOGGLE_PENDING);
    assert(settings_hit(&audio_panel,1180,1020,1040,400+offset)==SETTINGS_DISABLED);
    audio_panel.car_audio.wait_until=0;
    // A crashed service leaves both the socket pathname and snapshots behind.
    FILE *state_file=fopen("radio.state","w");
    assert(state_file && fputs("v1 0 1 3\n",state_file)>=0 && !fclose(state_file));
    audio_panel.bluetooth.on=true;
    audio_panel.bluetooth.prev_on=false;
    audio_panel.hotspot.on=false;
    audio_panel.hotspot.prev_on=true;
    audio_panel.bluetooth.wait_until=audio_panel.hotspot.wait_until=999999999999LL;
    audio_panel.next_refresh=0;
    settings_refresh(&audio_panel);
    assert(audio_panel.bluetooth.pending && audio_panel.hotspot.pending);
    assert(!close(daemon_fd));
    audio_panel.next_refresh=0;
    settings_refresh(&audio_panel);
    assert(audio_panel.car_audio.state==-1 && settings_confirmed_state(&audio_panel.car_audio)==TOGGLE_UNAVAILABLE);
    assert(!audio_panel.bluetooth.pending && !audio_panel.hotspot.pending);
    assert(!audio_panel.bluetooth.on && audio_panel.hotspot.on);
    assert(audio_panel.bluetooth.error && audio_panel.hotspot.error);
    assert(!unlink(addr.sun_path));
    daemon_fd=socket(AF_UNIX,SOCK_DGRAM,0);
    assert(daemon_fd>=0 && !bind(daemon_fd,(struct sockaddr*)&addr,sizeof addr));
    state_file=fopen("radio.state","w");
    assert(state_file && fputs("v1 1 0 0\n",state_file)>=0 && !fclose(state_file));
    audio_panel.next_refresh=0;
    settings_refresh(&audio_panel);
    assert(audio_panel.car_audio.state==1 && audio_panel.bluetooth.on && !audio_panel.hotspot.on);
    assert(!audio_panel.bluetooth.error && !audio_panel.hotspot.error);
    assert(!unlink("radio.state"));
    unsetenv("ALLPLAY_ROOTD_STATE");
    assert(unlink("car-audio")==0);
    audio_panel.next_refresh=0;
    settings_refresh(&audio_panel);
    assert(audio_panel.car_audio.state==-1 && settings_confirmed_state(&audio_panel.car_audio)==TOGGLE_UNAVAILABLE);
    assert(settings_hit(&audio_panel,1180,1020,1040,400+offset)==SETTINGS_DISABLED);
    assert(!close(daemon_fd) && !unlink(addr.sun_path));
    // Bug #6: Bluetooth/Hotspot refuse fake optimistic flip when rootd is offline and block clicks while pending.
    AllPlaySettings radio_panel={.native=true,.open=true,.quick=true,.drive=fd,.tab=PANEL_PHONES};
    assert(!setenv("ALLPLAY_ROOTD_SOCK","/tmp/nonexistent-allplay-rootd.sock",1));
    radio_panel.bluetooth.on=false;
    settings_activate(&radio_panel,SETTINGS_BLUETOOTH);
    assert(!radio_panel.bluetooth.on && radio_panel.bluetooth.error!=NULL && radio_panel.notice!=NULL);
    radio_panel.hotspot.on=true;
    settings_activate(&radio_panel,SETTINGS_HOTSPOT);
    assert(radio_panel.hotspot.on && radio_panel.hotspot.error!=NULL);
    radio_panel.bluetooth.pending=true;
    assert(settings_hit(&radio_panel,1180,1020,1040,161+offset)==SETTINGS_DISABLED);
    radio_panel.hotspot.wait_until=999999999999LL;
    assert(settings_hit(&radio_panel,1180,1020,1040,284+offset)==SETTINGS_DISABLED);
    unsetenv("ALLPLAY_ROOTD_SOCK");
    // Bug #2: PANEL_SOUND refreshes on card progress and cover art changes.
    AllPlaySettings sound_tick={.native=true,.open=true,.quick=true,.drive=fd,.tab=PANEL_SOUND};
    drive_init(&sound_tick);
    d.stage=2;
    d.cards.duration_ms=180000;
    d.cards.elapsed_ms=10000;
    strcpy(d.cards.title,"Track A");
    assert(pwrite(fd,&d,sizeof d,0)==sizeof d);
    assert(drive_tick(&sound_tick,true));
    sound_tick.next_status=0;
    d.cards.elapsed_ms=11000;
    assert(pwrite(fd,&d,sizeof d,0)==sizeof d);
    assert(drive_tick(&sound_tick,true));
    // Bug #3: Window memory applies immediately when connected & allowed, or defers with notice.
    AllPlaySettings width_panel={.native=true,.open=true,.quick=true,.drive=fd,.tab=PANEL_DISPLAY,
        .layout_flags=ALLPLAY_CONTROLS|ALLPLAY_CAN_EXPAND,.profile=1};
    width_panel.prefs.version=1;
    settings_activate(&width_panel,SETTINGS_WIDTH+2);
    assert(width_panel.prefs.phones[1].width==2 && width_panel.pending_width_request==ALLPLAY_EXPAND);
    width_panel.pending_width_request=0;
    width_panel.layout_flags=ALLPLAY_CONTROLS; // cannot expand right now
    settings_activate(&width_panel,SETTINGS_WIDTH+2);
    assert(width_panel.restore_width==2 && width_panel.pending_width_request==0 && width_panel.notice!=NULL);
    width_panel.restore_width_sent=2;
    settings_activate(&width_panel,SETTINGS_WIDTH+1); // already split, cancel deferred full
    assert(!width_panel.restore_width && !width_panel.restore_width_sent);
    assert(width_panel.pending_width_request==ALLPLAY_PROFILE_CANCEL);
    width_panel.pending_width_request=0;
    settings_activate(&width_panel,SETTINGS_WIDTH+2);
    width_panel.restore_width_sent=2;
    settings_activate(&width_panel,SETTINGS_WIDTH);
    assert(!width_panel.restore_width && !width_panel.restore_width_sent);
    assert(width_panel.pending_width_request==ALLPLAY_PROFILE_CANCEL);
    // Bug #7: Display page restore/fixed_size/delay persist to options-v1.
    width_panel.auto_restore=true;
    width_panel.fixed_size=false;
    width_panel.restore_seconds=ALLPLAY_RESTORE_DEFAULT_SECONDS;
    settings_activate(&width_panel,SETTINGS_AUTO_RESTORE);
    settings_activate(&width_panel,SETTINGS_FIXED_SIZE);
    settings_activate(&width_panel,SETTINGS_DELAY_INCREASE);
    assert(!width_panel.auto_restore && width_panel.fixed_size && width_panel.restore_seconds==6);
    AllPlaySettings reloaded={0};
    drive_init(&reloaded);
    assert(reloaded.options_loaded && !reloaded.auto_restore && reloaded.fixed_size && reloaded.restore_seconds==6);
    // Bug #8: Hook failure feedback reverts geofence switch and reports error; OTA hook failure is tracked.
    width_panel.tab=PANEL_ADVANCED;
    settings_activate(&width_panel,SETTINGS_GEOFENCE);
    assert(width_panel.geofence);
    settings_sync_hooks(&width_panel,ALLPLAY_HOOK_FAILED,ALLPLAY_HOOK_FAILED);
    assert(!width_panel.geofence && width_panel.geofence_error!=NULL && width_panel.ota_hook==ALLPLAY_HOOK_FAILED);
    render(&width_panel,"advanced-hook-failed");
    settings_sync_hooks(&width_panel,ALLPLAY_HOOK_DETACH_FAILED,ALLPLAY_HOOK_DETACH_FAILED);
    assert(width_panel.geofence_error && strstr(width_panel.geofence_error,"关闭失败"));
    assert(width_panel.ota_hook==ALLPLAY_HOOK_DETACH_FAILED);
    assert(settings_hit(&width_panel,1180,1020,1040,356+offset)==SETTINGS_DISABLED);
    render(&width_panel,"advanced-detach-failed");
    settings_sync_hooks(&width_panel,ALLPLAY_HOOK_INACTIVE,ALLPLAY_HOOK_INACTIVE);
    assert(!width_panel.geofence_error && !width_panel.geofence);
    // Bug #9: Updater busy flag disables controls and blocks heavy commands with busy notice.
    width_panel.update_open=true;
    width_panel.update.flags=128|16|256; // online + available + busy
    assert(settings_hit(&width_panel,1180,1020,300,294+offset)==SETTINGS_DISABLED);
    assert(settings_hit(&width_panel,1180,1020,1040,416+offset)==SETTINGS_DISABLED);
    settings_activate(&width_panel,SETTINGS_CHECK);
    assert(width_panel.notice!=NULL && strstr(width_panel.notice,"正在执行"));
    settings_activate(&width_panel,SETTINGS_AUTOCHECK);
    assert(strstr(width_panel.notice,"正在执行"));
    // An intervening completion must not swallow a rejected request.
    struct UpdateDisplay finished={.flags=128|512};
    assert(settings_sync_update(&width_panel,finished));
    assert(strstr(width_panel.notice,"未受理"));
    width_panel.notice=NULL;
    finished.flags|=1;
    assert(settings_sync_update(&width_panel,finished) && !width_panel.notice);
    // Dynamic hot-toggle settings: speed + linked assist label, voice recovery, Atom AEC capability.
    width_panel.update_open=false;
    width_panel.tab=PANEL_DISPLAY;
    width_panel.show_speed=false;
    width_panel.assist_label=false;
    assert(settings_hit(&width_panel,1180,1020,1040,711+offset)==SETTINGS_SHOW_SPEED);
    assert(settings_hit(&width_panel,1180,1020,1040,813+offset)==SETTINGS_DISABLED);
    settings_activate(&width_panel,SETTINGS_SHOW_SPEED);
    assert(width_panel.show_speed && !width_panel.assist_label);
    assert(settings_hit(&width_panel,1180,1020,1040,813+offset)==SETTINGS_ASSIST_LABEL);
    settings_activate(&width_panel,SETTINGS_ASSIST_LABEL);
    assert(width_panel.show_speed && width_panel.assist_label);
    // Turning speed off automatically disables and clears assist_label.
    settings_activate(&width_panel,SETTINGS_SHOW_SPEED);
    assert(!width_panel.show_speed && !width_panel.assist_label);
    assert(settings_hit(&width_panel,1180,1020,1040,813+offset)==SETTINGS_DISABLED);
    // Re-enable speed + assist and verify persistence + env override.
    settings_activate(&width_panel,SETTINGS_SHOW_SPEED);
    settings_activate(&width_panel,SETTINGS_ASSIST_LABEL);
    width_panel.tab=PANEL_ADVANCED;
    width_panel.live.stamp=1000;
    width_panel.live.capabilities=0;
    assert(settings_hit(&width_panel,1180,1020,1040,460+offset)==SETTINGS_VOICE_RECOVERY);
    assert(settings_hit(&width_panel,1180,1020,1040,564+offset)==SETTINGS_DISABLED);
    settings_activate(&width_panel,SETTINGS_VOICE_RECOVERY);
    assert(width_panel.voice_recovery);
    width_panel.live.capabilities=DRIVE_CAP_ATOM_VOICE;
    assert(settings_hit(&width_panel,1180,1020,1040,564+offset)==SETTINGS_ATOM_AEC);
    settings_activate(&width_panel,SETTINGS_ATOM_AEC);
    assert(width_panel.atom_aec);
    render(&width_panel,"advanced-options");
    AllPlaySettings persisted={0};
    drive_init(&persisted);
    assert(persisted.options_loaded && persisted.show_speed && persisted.assist_label &&
           persisted.voice_recovery && persisted.atom_aec);
    assert(!setenv("ALLPLAY_SPEED","0",1) && !setenv("ALLPLAY_ATOM_AEC","0",1));
    AllPlaySettings overridden={0};
    drive_init(&overridden);
    assert(!overridden.show_speed && !overridden.assist_label &&
           overridden.voice_recovery && !overridden.atom_aec);
    assert(!setenv("ALLPLAY_ASSIST_LABEL","0",1) && !setenv("ALLPLAY_VOICE_RECOVERY","0",1));
    drive_init(&overridden);
    assert(!overridden.show_speed && !overridden.assist_label && !overridden.voice_recovery && !overridden.atom_aec);
    overridden.native=overridden.open=overridden.quick=true;
    bool old_fixed=overridden.fixed_size;
    settings_activate(&overridden,SETTINGS_FIXED_SIZE);
    unsetenv("ALLPLAY_VOICE_RECOVERY");
    unsetenv("ALLPLAY_ASSIST_LABEL");
    unsetenv("ALLPLAY_SPEED");
    unsetenv("ALLPLAY_ATOM_AEC");
    drive_init(&persisted);
    assert(persisted.fixed_size!=old_fixed && persisted.show_speed && persisted.assist_label &&
           persisted.voice_recovery && persisted.atom_aec);
    unlink(".allplay-options-v1");
    settings_activate(&s,settings_hit(&s,1180,1020,587,215+offset));
    assert(s.tab==PANEL_PHONES);
    render(&s,"phones");
    assert(settings_hit(&s,1180,1020,87,103)==SETTINGS_DISABLED);
    s.layout_flags=ALLPLAY_CONTROLS|ALLPLAY_CAN_EXPAND;
    assert(settings_hit(&s,1180,1020,87,103)==SETTINGS_EXPAND);
    strcpy(s.search.phones.adapter,s.devices.adapter);
    assert(settings_hit(&s,1180,1020,87,103)==SETTINGS_DISABLED);
    assert(settings_hit(&s,1180,1020,87,917)==SETTINGS_CANCEL_SEARCH);
    s.search.phones.adapter[0]=0;
    assert(settings_hit(&s,1180,1020,1060,491+offset)==SETTINGS_DISABLED);
    assert(settings_hit(&s,1180,1020,1050,594+offset)==SETTINGS_FORGET+1);
    settings_activate(&s,SETTINGS_FORGET+1);
    assert(*s.confirm_id && settings_hit(&s,1180,1020,130,364+offset)==SETTINGS_DISABLED);
    settings_activate(&s,SETTINGS_KEEP);
    settings_activate(&s,settings_hit(&s,1180,1020,87,408));
    assert(s.tab==PANEL_SOUND);
    for (int mode=0; mode<DRIVE_WHEEL_COUNT; ++mode) {
        SettingsAction choice=settings_hit(&s,1180,1020,658+182*mode,477+offset);
        assert((int)choice==SETTINGS_WHEEL+mode);
        settings_activate(&s,choice);
        assert(s.wheel_mode==mode && s.prefs.phones[0].audio==0);
    }
    settings_activate(&s,settings_hit(&s,1180,1020,710,579+offset));
    assert(s.prefs.phones[0].media==90);
    settings_activate(&s,SETTINGS_PROMPT_UP);
    assert(s.prefs.phones[0].prompt==100);
    render(&s,"sound");
    settings_activate(&s,SETTINGS_TAB+PANEL_DISPLAY);
    settings_activate(&s,settings_hit(&s,1180,1020,903,157+offset));
    assert(s.prefs.phones[0].performance==1);
    render(&s,"display");
    settings_activate(&s,SETTINGS_TAB+PANEL_HOTSPOT);
    strcpy(s.hotspot_info.value.ssid,"Test;AP");
    strcpy(s.hotspot_info.value.password,"fixture-only");
    settings_activate(&s,settings_hit(&s,1180,1020,930,780+offset));
    assert(s.qr);
    render(&s,"fixture-qr");
    settings_activate(&s,SETTINGS_QR);
    assert(!s.qr);
    settings_activate(&s,SETTINGS_REVEAL);
    assert(s.reveal);
    settings_activate(&s,SETTINGS_TAB+PANEL_DIAGNOSTICS);
    assert(!s.reveal && !s.hotspot_info.value.ssid[0]);
    settings_activate(&s,SETTINGS_REPORT);
    FILE *f=fopen(".bm-carplay-diagnostic.txt","r");
    char text[512]={0};
    assert(f && fread(text,1,sizeof text-1,f)>0);
    fclose(f);
    assert(strstr(text,"product=Bm Carplay\n") && strstr(text,"last_active_fps=45") && !strstr(text,"fixture") && !strstr(text,"示例"));
    settings_activate(&s,SETTINGS_BACK);
    assert(!s.open && !s.reveal && !s.qr);
    AllPlaySettings next={0};
    drive_init(&next);
    assert(next.prefs.theme==1 && next.prefs.phones[0].media==90);
    assert(next.wheel_mode==DRIVE_WHEEL_CARPLAY);
    FILE *bad=fopen(".allplay-wheel-v1","wb");
    assert(bad && fputc(255,bad)==255 && !fclose(bad));
    drive_init(&next);
    assert(next.wheel_mode==DRIVE_WHEEL_AUTO && next.prefs.phones[0].media==90);
    close(fd);
    unlink(".allplay-wheel-v1");
    unlink(".allplay-options-v1");
    unlink(".bm-carplay-diagnostic.txt");
    unlink(".allplay-preferences-v1");
    assert(!chdir("/") && !rmdir(tmp));
}
