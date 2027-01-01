#pragma once
#include "share_usage.h"
#include <limits.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>

// Preferences belong to the unprivileged viewer only. Keep credentials,
// location and media data out of both durable settings and diagnostics.
static bool drive_path(char *out, size_t n, const char *name) {
    const char *home = getenv("HOME");
    const char *prefix = !strcmp(name, "diagnostic.txt") ? "bm-carplay" : "allplay";
    return home && *home == '/' && snprintf(out,n,"%s/.%s-%s",home,prefix,name) < (int)n;
}
static bool drive_write(const char *name, const void *data, size_t size) {
    char path[PATH_MAX], tmp[PATH_MAX];
    if (!drive_path(path,sizeof path,name) ||
        snprintf(tmp,sizeof tmp,"%s.XXXXXX",path) >= (int)sizeof tmp) return false;
    int fd = mkstemp(tmp);
    if (fd < 0) return false;
    bool ok = write(fd,data,size) == (ssize_t)size;
    if (close(fd) || !ok || rename(tmp,path)) { unlink(tmp); return false; }
    return true;
}

void drive_save(AllPlaySettings *s) {
    if (s->drive >= 0 && !drive_write("preferences-v1",&s->prefs,sizeof s->prefs)) {
        s->notice = "偏好保存失败，本次仍生效";
        s->notice_until = now_ms()+3500;
    }
}

static bool drive_read(const char *name, void *data, size_t size) {
    char path[PATH_MAX];
    if (!drive_path(path,sizeof path,name)) return false;
    int fd = open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC|O_NONBLOCK);
    if (fd < 0) return false;
    struct stat st;
    bool ok = !fstat(fd,&st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        st.st_size == (off_t)size && read(fd,data,size) == (ssize_t)size;
    close(fd);
    return ok;
}

typedef struct {
    int version;
    unsigned char auto_restore;
    unsigned char fixed_size;
    unsigned char restore_seconds;
    unsigned char show_speed;
    unsigned char assist_label;
    unsigned char voice_recovery;
    unsigned char atom_aec;
    unsigned char reserved[5];
} AllPlayOptions;

static int env_toggle(const char *name) {
    const char *val = getenv(name);
    if (!val || !*val) return -1;
    if (!strcmp(val, "1")) return 1;
    if (!strcmp(val, "0")) return 0;
    return -1;
}

void drive_save_options(AllPlaySettings *s) {
    if (s->drive < 0) return;
    AllPlayOptions opt = {
        .version = 1,
        .auto_restore = s->auto_restore ? 1 : 0,
        .fixed_size = s->fixed_size ? 1 : 0,
        .restore_seconds = (unsigned char)s->restore_seconds,
        .show_speed = s->saved_options.speed,
        .assist_label = s->saved_options.assist,
        .voice_recovery = s->saved_options.retry,
        .atom_aec = s->saved_options.aec,
    };
    if (!drive_write("options-v1", &opt, sizeof opt)) {
        s->notice = "选项保存失败，本次仍生效";
        s->notice_until = now_ms() + 3500;
    } else {
        s->options_loaded = true;
    }
}

void drive_init(AllPlaySettings *s) {
    s->drive = drive_fd();
    s->last_display = -1;
    s->neighbors = -1;
    s->geofence_hook = -1;
    s->ota_hook = -1;
    s->auto_restore = true;
    s->fixed_size = false;
    s->restore_seconds = ALLPLAY_RESTORE_DEFAULT_SECONDS;
    s->show_speed = false;
    s->assist_label = false;
    s->voice_recovery = false;
    s->atom_aec = false;
    s->options_loaded = false;
    // Keep the byte layout of every existing phone profile intact.
    if (s->drive < 0 || !drive_read("wheel-v1",&s->wheel_mode,sizeof s->wheel_mode) ||
        s->wheel_mode >= DRIVE_WHEEL_COUNT) s->wheel_mode = DRIVE_WHEEL_AUTO;
    if (s->drive >= 0) {
        AllPlayOptions opt = {0};
        if (drive_read("options-v1", &opt, sizeof opt) && opt.version == 1 &&
            opt.auto_restore <= 1 && opt.fixed_size <= 1 &&
            opt.restore_seconds >= ALLPLAY_RESTORE_MIN_SECONDS &&
            opt.restore_seconds <= ALLPLAY_RESTORE_MAX_SECONDS &&
            opt.show_speed <= 1 && opt.assist_label <= 1 &&
            opt.voice_recovery <= 1 && opt.atom_aec <= 1) {
            s->auto_restore = opt.auto_restore != 0;
            s->fixed_size = opt.fixed_size != 0;
            s->restore_seconds = opt.restore_seconds;
            s->show_speed = opt.show_speed != 0;
            s->assist_label = opt.assist_label != 0;
            s->voice_recovery = opt.voice_recovery != 0;
            s->atom_aec = opt.atom_aec != 0;
            s->options_loaded = true;
        }
    }
    s->saved_options.speed = s->show_speed;
    s->saved_options.assist = s->assist_label;
    s->saved_options.retry = s->voice_recovery;
    s->saved_options.aec = s->atom_aec;
    int flag;
    if ((flag = env_toggle("ALLPLAY_SPEED")) >= 0) s->show_speed = flag != 0;
    if ((flag = env_toggle("ALLPLAY_ASSIST_LABEL")) >= 0) s->assist_label = flag != 0;
    if ((flag = env_toggle("ALLPLAY_VOICE_RECOVERY")) >= 0) s->voice_recovery = flag != 0;
    if ((flag = env_toggle("ALLPLAY_ATOM_AEC")) >= 0) s->atom_aec = flag != 0;
    if (!s->show_speed) s->assist_label = false;
    if (s->drive < 0 || !drive_read("preferences-v1",&s->prefs,sizeof s->prefs))
        s->prefs.version = 0;
    bool ok = s->prefs.version == 1 && (unsigned)s->prefs.theme <= 2 &&
        (unsigned)s->prefs.cards <= 1 && (unsigned)s->prefs.idle_share <= 1 &&
        (unsigned)s->prefs.auto_open <= 1;
    s->prefs.primary[17] = s->prefs.adapter[17] = 0;
    for (int i=0; ok && i<=DEVICE_LIMIT; ++i) {
        struct PhoneProfile *p = &s->prefs.phones[i];
        p->id[17] = p->adapter[17] = 0;
        ok = (unsigned)p->audio <= 4 && (unsigned)p->media <= 100 && (unsigned)p->prompt <= 100 &&
             (unsigned)p->performance <= 2 && (unsigned)p->width <= 2;
    }
    if (!ok) {
        memset(&s->prefs,0,sizeof s->prefs);
        s->prefs.version = 1;
        s->prefs.phones[0].media = s->prefs.phones[0].prompt = 100;
    }
}

static void drive_apply(AllPlaySettings *s) {
    const struct PhoneProfile *p = &s->prefs.phones[s->profile];
    s->dark = s->prefs.theme == 2 || (!s->prefs.theme && s->live.night == 1);
    if (s->drive < 0) return;
    printf("mix %d %d\ntheme %d 0\ncards %d 0\n",p->audio,p->media*101+p->prompt,s->dark,s->prefs.cards);
    printf("wheel %d 0\n",s->wheel_mode);
    printf("speed %d %d\nvoice %d %d\n",
           s->show_speed ? 1 : 0, (s->show_speed && s->assist_label) ? 1 : 0,
           s->voice_recovery ? 1 : 0, s->atom_aec ? 1 : 0);
    s->last_display = -1;
}

static int active_profile(AllPlaySettings *s) {
    if (s->live.stage != 2) return 0;
    if (!s->devices_available) return s->profile;
    for (size_t i=0; i<s->devices.count; ++i) {
        const PairedDevice *d = &s->devices.items[i];
        if (!(d->flags & DEVICE_ACTIVE)) continue;
        int empty = 0;
        for (int j=1; j<=DEVICE_LIMIT; ++j) {
            const struct PhoneProfile *p = &s->prefs.phones[j];
            if (!strcmp(d->id,p->id) && !strcmp(p->adapter,s->devices.adapter)) return j;
            if (!*p->id && !empty) empty = j;
        }
        if (!empty) return 0;
        struct PhoneProfile *p = &s->prefs.phones[empty];
        *p = s->prefs.phones[0];
        strcpy(p->id,d->id);
        strcpy(p->adapter,s->devices.adapter);
        drive_save(s);
        return empty;
    }
    return 0;
}

static int neighbor_count(const Hotspot *ap) {
    if (!hotspot_valid(ap)) return -1;
    FILE *file = fopen("/proc/net/arp","r");
    if (!file) return -1;
    char line[256], ip[16], iface[16];
    unsigned flags;
    int n = 0;
    while (fgets(line,sizeof line,file))
        if (sscanf(line,"%15s %*s %x %*s %*s %15s",ip,&flags,iface)==3 && (flags&2) &&
            !strcmp(iface,ap->ifname) && hotspot_contains(ap,ip)) ++n;
    if (ferror(file)) n = -1;
    fclose(file);
    return n;
}

static void usage_tick(AllPlaySettings *s, long long now) {
    if (now < s->next_usage) return;
    s->next_usage = now+5000;
    s->neighbors = neighbor_count(&s->network);
    if (s->sim_share.state != SIM_SHARE_ACTIVE) {
        s->no_clients = s->valid_usage = s->sharing = 0;
        s->session_bytes = 0;
        return;
    }
    if (s->prefs.idle_share && !s->neighbors && !s->live.stage && s->live.stamp) {
        if (!s->no_clients) s->no_clients = now;
        if (now-s->no_clients >= 300000 && !s->sim_share.wait_until) {
            ask_allplay_rootd("sim-share","off");
            s->no_clients = now;
        }
    } else s->no_clients = 0;
    time_t t = time(NULL);
    struct tm tm;
    if (!localtime_r(&t,&tm)) return;
    const int month = (tm.tm_year+1900)*100 + tm.tm_mon+1;
    if (month != s->prefs.month) {
        s->prefs.month = month;
        s->prefs.month_bytes = 0;
        s->sharing = false;
    }
    FILE *f = fopen(SHARE_USAGE_PATH,"r");
    unsigned long long total;
    long long at;
    unsigned index;
    s->valid_usage = f && fscanf(f,"%lld %u %llu",&at,&index,&total)==3 &&
        at<=now && at>now-35000 && index==s->network.index;
    if (f) fclose(f);
    if (!s->valid_usage) return;
    unsigned long long diff = !s->sharing ? 0 : total < s->last_bytes ? total : total-s->last_bytes;
    s->sharing = true;
    s->last_bytes = total;
    s->session_bytes += diff;
    s->prefs.month_bytes += diff;
    if (diff) drive_save(s);
}

static void drive_devices(AllPlaySettings *s, long long now) {
    if (*s->prefs.primary && now >= s->next_primary &&
        !strcmp(s->devices.adapter,s->prefs.adapter)) {
        for (size_t i=0; i<s->devices.count; ++i)
            if (!strcmp(s->devices.items[i].id,s->prefs.primary) &&
                phone_request(s,&s->devices.items[i],"prefer")) s->next_primary = now+60000;
    }
    if (!*s->pending_phone) return;
    if (now >= s->switch_until || strcmp(s->devices.adapter,s->pending_adapter)) {
        s->notice = "未能切换手机，请重试";
        s->notice_until = now+3500;
        *s->pending_phone = 0;
    } else if (s->devices.ready && !s->live.stage && !s->live.paused) {
        for (size_t i=0; i<s->devices.count; ++i) {
            const PairedDevice *d = &s->devices.items[i];
            if (!strcmp(d->id,s->pending_phone) && can_connect(s,d)) {
                device_request(s,d,false);
                *s->pending_phone = 0;
                break;
            }
        }
    }
}

static bool refresh_update(AllPlaySettings *s) {
    struct UpdateDisplay d={0};
    FILE *file=fopen("/run/allplay-update.status","r");
    if (file) {
        if (fscanf(file,"%d %d %lld %31s %159[^\n] %191[^\n]",&d.flags,&d.build,
                   &d.checked,d.version,d.status,d.notes)<5) d.flags=0;
        fclose(file);
    }
    return settings_sync_update(s, d);
}

bool settings_sync_update(AllPlaySettings *s, struct UpdateDisplay d) {
    if (memcmp(&d,&s->update,sizeof d)) {
        if ((s->update.flags & 128) && (d.flags & 128) && (d.flags >> 9) &&
            (s->update.flags >> 9) != (d.flags >> 9)) {
            s->notice = "请求未受理，更新服务忙，请重试";
            s->notice_until = now_ms() + 3500;
            s->update_confirm = SETTINGS_NONE;
        }
        if (s->update.build!=d.build) s->update_confirm=SETTINGS_NONE;
        s->update=d;
        return true;
    }
    return false;
}

bool drive_tick(AllPlaySettings *s, bool hidden) {
    if (s->drive < 0) return false;
    long long now = now_ms();
    bool changed = false;
    if (now >= s->next_status) {
        s->next_status = now + 500;
        update_send('V');
        if (s->update_confirm && now>=s->notice_until) s->update_confirm=SETTINGS_NONE;
        HomeState previous = home_state(s);
        DriveStatus next = {0};
        if (pread(s->drive,&next,sizeof next,0) != sizeof next || next.stamp>now ||
            next.stamp<now-3500 || (unsigned)next.stage>3 || (unsigned)next.path>3)
            memset(&next,0,sizeof next);
        next.cards.title[sizeof next.cards.title-1] = 0;
        next.cards.artist[sizeof next.cards.artist-1] = 0;
        next.cards.instruction[sizeof next.cards.instruction-1] = 0;
        next.cards.lane[sizeof next.cards.lane-1] = 0;
        if (next.connected_since<0 || next.connected_since>next.stamp) next.connected_since=0;
        // Opening settings pauses projection. Show the last visible sample,
        // never count that deliberate pause as a rendering failure.
        if (next.stage!=2 || next.connected_since!=s->live.connected_since)
            s->fps_known=false;
        if (!hidden && next.stage==2 && next.fps>0) {
            s->last_fps=next.fps;
            s->fps_known=true;
        }
        changed = s->quick && (next.stage!=s->live.stage || next.paused!=s->live.paused ||
            next.music!=s->live.music || next.wheel_target!=s->live.wheel_target ||
            next.capabilities!=s->live.capabilities ||
            !!next.stamp!=!!s->live.stamp ||
            (s->tab==PANEL_DIAGNOSTICS && (next.cpu!=s->live.cpu || next.path!=s->live.path ||
             next.rss!=s->live.rss || next.slow!=s->live.slow)) ||
            ((s->tab==PANEL_HOME || s->tab==PANEL_SOUND) && (next.art!=s->live.art ||
             memcmp(&next.cards,&s->live.cards,sizeof next.cards))) ||
            (s->tab==PANEL_HOME &&
             (next.stamp-next.connected_since)/60000!=(s->live.stamp-s->live.connected_since)/60000));
        bool apply = s->last_display < 0 || next.night != s->live.night;
        if (next.stamp) {
            if (s->observed && s->prefs.auto_open && s->live.stage != 2 && next.stage == 2 &&
                !s->open && s->live.stamp && now-s->live.stamp < 3500) s->launch = true;
            s->observed = true;
        }
        if (next.art!=s->live.art) {
            if (!next.art || pread(s->drive,s->art,sizeof s->art,4096)!=sizeof s->art) {
                memset(s->art,0,sizeof s->art);
                next.art=0;
            }
        }
        if (s->quick && s->update_open && refresh_update(s)) changed=true;
        s->live = next;
        if (now >= s->next_devices || *s->pending_phone) {
            s->next_devices = now+1000;
            if (!s->open) settings_refresh(s);
            drive_devices(s,now);
            if (s->quick && s->tab==PANEL_HOTSPOT && now>=s->next_usage) changed=true;
            usage_tick(s,now);
            int profile = active_profile(s);
            if (profile != s->profile) {
                s->profile = profile;
                changed = true;
                s->restore_width = profile ? s->prefs.phones[profile].width : 0;
                s->restore_width_sent = 0;
                apply = true;
            }
        }
        if (settings_home_visible(s) && home_state(s) != previous) changed = true;
        if (apply) { drive_apply(s); changed = true; }
    }
    int mode = s->prefs.phones[s->profile].performance;
    if (s->last_display != mode*2+hidden) {
        printf("display %d %d\n",hidden,mode);
        s->last_display = mode*2+hidden;
    }
    return changed;
}

static bool switching_possible(const AllPlaySettings *s, const PairedDevice *d) {
    return s->drive >= 0 && (s->live.stage == 2 || s->live.paused) &&
           (d->flags & DEVICE_IAP) && !(d->flags & (DEVICE_ACTIVE|DEVICE_REMOVING|DEVICE_CONNECTING|DEVICE_BLOCKED));
}

static void drive_action(AllPlaySettings *s, SettingsAction action) {
    struct PhoneProfile *p = &s->prefs.phones[s->profile];
    if (action==SETTINGS_UPDATE) {
        s->update_open=true; s->update_confirm=SETTINGS_NONE; s->notice=NULL;
        refresh_update(s);
        return;
    }
    if (action>=SETTINGS_CHECK && action<=SETTINGS_AUTOINSTALL) {
        if (!s->update_open) return;
        if (s->update.flags & 256) {
            s->notice = "正在执行上一项操作，请稍候";
            s->notice_until = now_ms() + 2500;
            return;
        }
        if ((action==SETTINGS_INSTALL || action==SETTINGS_ROLLBACK ||
             (action==SETTINGS_AUTOINSTALL && !(s->update.flags&4))) &&
            (s->update_confirm!=action || now_ms()>=s->notice_until)) {
            s->update_confirm=action;
            s->notice="更新原安装目录，下次启动生效。再次点击确认";
            s->notice_until=now_ms()+6000;
            return;
        }
        s->update_confirm=SETTINGS_NONE;
        s->notice=update_send("cdirosatx"[action-SETTINGS_CHECK])?"已发送，等待更新服务确认":"更新服务不可用";
        s->notice_until=now_ms()+2500;
        return;
    }
    if (action >= SETTINGS_WHEEL && action < SETTINGS_PRIMARY) {
        s->wheel_mode = action - SETTINGS_WHEEL;
        if (s->drive >= 0) {
            if (!drive_write("wheel-v1",&s->wheel_mode,sizeof s->wheel_mode)) {
                s->notice = "方向盘偏好保存失败，本次仍生效";
                s->notice_until = now_ms()+3500;
            }
            printf("wheel %d 0\n",s->wheel_mode);
        }
        return;
    }
    if (action < SETTINGS_PERFORMANCE) s->prefs.theme=action-SETTINGS_THEME;
    else if (action < SETTINGS_WIDTH) p->performance=action-SETTINGS_PERFORMANCE;
    else if (action < SETTINGS_MIX) {
        p->width = action - SETTINGS_WIDTH;
        s->restore_width = 0;
        s->restore_width_sent = 0;
        s->pending_width_request = 0;
        if (p->width == 0) {
            if (s->profile && s->native) s->pending_width_request = ALLPLAY_PROFILE_CANCEL;
            s->notice = "已改为跟随全局窗口大小";
            s->notice_until = now_ms() + 3500;
        } else if (!s->profile) {
            s->notice = "已保存默认模板，新连接手机生效";
            s->notice_until = now_ms() + 3500;
        } else if (s->native && (s->layout_flags & ALLPLAY_CONTROLS)) {
            bool wide = (s->layout_flags & ALLPLAY_WIDE) != 0;
            if (p->width == 2 && !wide && (s->layout_flags & ALLPLAY_CAN_EXPAND)) {
                s->pending_width_request = ALLPLAY_EXPAND;
                s->notice = "窗口记忆已保存并切换为全屏";
                s->notice_until = now_ms() + 3500;
            } else if (p->width == 1 && wide) {
                s->pending_width_request = ALLPLAY_SHRINK;
                s->notice = "窗口记忆已保存并切换为分屏";
                s->notice_until = now_ms() + 3500;
            } else if ((p->width == 2) == wide) {
                // A previous width may still be waiting for Park in QtCar.
                s->pending_width_request = ALLPLAY_PROFILE_CANCEL;
                s->notice = "窗口记忆已保存";
                s->notice_until = now_ms() + 3500;
            } else {
                s->restore_width = p->width;
                s->notice = "下次连接或驻车生效";
                s->notice_until = now_ms() + 3500;
            }
        } else {
            s->restore_width = p->width;
            s->notice = "下次连接或驻车生效";
            s->notice_until = now_ms() + 3500;
        }
    }
    else if (action < SETTINGS_MEDIA_DOWN) p->audio=action-SETTINGS_MIX;
    else switch (action) {
    case SETTINGS_RECONNECT: case SETTINGS_PAUSE: case SETTINGS_RESUME:
        *s->pending_phone = 0;
        printf("session %d 0\n",action==SETTINGS_RECONNECT?2:action==SETTINGS_PAUSE);
        return;
    case SETTINGS_PREV_TRACK: case SETTINGS_PLAY: case SETTINGS_NEXT_TRACK:
        if (s->live.stage==2) printf("media %d 0\n",(int)action-SETTINGS_PREV_TRACK);
        return;
    case SETTINGS_MEDIA_DOWN: if (p->media>=10) p->media-=10; break;
    case SETTINGS_MEDIA_UP: if (p->media<=90) p->media+=10; break;
    case SETTINGS_PROMPT_DOWN: if (p->prompt>=10) p->prompt-=10; break;
    case SETTINGS_PROMPT_UP: if (p->prompt<=90) p->prompt+=10; break;
    case SETTINGS_CARDS: s->prefs.cards=!s->prefs.cards; break;
    case SETTINGS_IDLE_SHARE: s->prefs.idle_share=!s->prefs.idle_share; break;
    case SETTINGS_SHOW_SPEED:
        s->show_speed = !s->show_speed;
        s->saved_options.speed = s->show_speed;
        if (!s->show_speed) s->saved_options.assist = s->assist_label = false;
        drive_save_options(s);
        if (s->drive >= 0)
            printf("speed %d %d\n", s->show_speed ? 1 : 0, (s->show_speed && s->assist_label) ? 1 : 0);
        return;
    case SETTINGS_ASSIST_LABEL:
        if (!s->show_speed) return;
        s->saved_options.assist = s->assist_label = !s->assist_label;
        drive_save_options(s);
        if (s->drive >= 0) printf("speed 1 %d\n", s->assist_label ? 1 : 0);
        return;
    case SETTINGS_VOICE_RECOVERY:
        s->saved_options.retry = s->voice_recovery = !s->voice_recovery;
        drive_save_options(s);
        if (s->drive >= 0) printf("voice %d %d\n", s->voice_recovery ? 1 : 0, s->atom_aec ? 1 : 0);
        return;
    case SETTINGS_ATOM_AEC:
        if (!(s->live.capabilities & DRIVE_CAP_ATOM_VOICE)) return;
        s->saved_options.aec = s->atom_aec = !s->atom_aec;
        drive_save_options(s);
        if (s->drive >= 0) printf("voice %d %d\n", s->voice_recovery ? 1 : 0, s->atom_aec ? 1 : 0);
        return;
    case SETTINGS_REPAIR_FRAME: case SETTINGS_REPAIR_AUDIO:
        printf("repair %d 0\n",action==SETTINGS_REPAIR_FRAME?1:2);
        s->notice=action==SETTINGS_REPAIR_AUDIO ? "已请求重新打开音频输出" : "已请求刷新画面";
        s->notice_until=now_ms()+3000;
        return;
    case SETTINGS_REPORT: {
        char report[320];
        DriveStatus *d=&s->live;
        int n=snprintf(report,sizeof report,"product=" BM_CARPLAY_NAME "\nversion=%s\nstage=%d\npath=%d\nfps=%d\nlast_active_fps=%d\nslow=%d\ncpu_pct=%d\nrss_mib=%d\n",
                       ALLPLAY_VERSION,d->stage,d->path,d->fps,s->fps_known?s->last_fps:-1,d->slow,d->cpu,d->rss);
        s->notice=n>0 && n<(int)sizeof report && drive_write("diagnostic.txt",report,n) ?
                  "已保存到 ~/.bm-carplay-diagnostic.txt" : "未能保存诊断报告";
        s->notice_until=now_ms()+3500;
        return;
    }
    case SETTINGS_SHOW_QR:
        if (s->tab==PANEL_HOTSPOT && *s->hotspot_info.value.ssid) {
            s->qr=true;
            s->reveal=false;
            s->reveal_until=now_ms()+30000;
        }
        return;
    default: return;
    }
    drive_save(s);
    drive_apply(s);
}
