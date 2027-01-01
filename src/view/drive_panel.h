#pragma once
#include "../../core/common/product_name.h"
#include "../../third_party/qr/qrcodegen.h"

static void draw_wifi_code(cairo_t *c, const HotspotInfo *info) {
    enum { CAP = qrcodegen_BUFFER_LEN_FOR_VERSION(12) };
    uint8_t temp[CAP], code[CAP];
    char data[240] = "WIFI:T:WPA;S:";
    const char *fields[] = {info->ssid,info->password};
    for (int i=0; i<2; i++) {
        char *p = data+strlen(data);
        for (const char *v=fields[i]; *v; ++v) {
            if (strchr("\\;,:\"", *v)) *p++ = '\\';
            *p++ = *v;
        }
        strcpy(p,i ? ";;" : ";P:");
    }
    if (qrcodegen_encodeText(data,temp,code,qrcodegen_Ecc_MEDIUM,1,12,qrcodegen_Mask_AUTO,true)) {
        int size = qrcodegen_getSize(code);
        int px = 480/(size+8), start = (PAGE_W-size*px)/2;
        cairo_set_source_rgb(c,1,1,1);
        cairo_rectangle(c,PAGE_W/2-240,210,480,480);
        cairo_fill(c);
        cairo_set_source_rgb(c,0,0,0);
        for (int i=0;i<size;i++) for (int j=0;j<size;j++)
            if (qrcodegen_getModule(code,i,j))
                cairo_rectangle(c,start+i*px,450-size*px/2+j*px,px,px);
        cairo_fill(c);
        label(c,"扫码加入热点",PAGE_W/2-90,753,28,true,INK);
    } else label(c,"无法生成二维码",PAGE_W/2-100,450,26,true,FAILED);
    explicit_bzero(temp,sizeof temp);
    explicit_bzero(code,sizeof code);
    explicit_bzero(data,sizeof data);
    label(c,"轻触任意位置关闭  ·  30 秒后自动隐藏",PAGE_W/2-212,807,23,false,SECONDARY);
}

static void panel_text(cairo_t *c, const char *text, int x, int y, int width, int size, unsigned ink) {
    char safe[256];
    if (!device_copy_name(safe,sizeof safe,text)) return;
    cairo_save(c);
    cairo_rectangle(c,x,y-30,width,60);
    cairo_clip(c);
    label(c,safe,x,y,size,true,ink);
    cairo_restore(c);
}

// The same layout pass builds the touch targets and paints the panel. All
// coordinates are in the existing settings viewport, including wide mode.
typedef struct {
    cairo_t *c;
    const AllPlaySettings *s;
    double x, y;
    int left, right;
    unsigned group, accent, line, tray, button;
    SettingsAction hit;
} Panel;

static void target(Panel *p, int x, int y, int w, int h, SettingsAction action) {
    if (!p->c && p->x>=x && p->x<x+w && p->y>=y-h/2 && p->y<y+h/2)
        p->hit=action;
}

static void box(cairo_t *c, int x, int y, int w, int h, int radius, unsigned fill) {
    color(c,fill);
    carplay_rounded(c,x+w*.5,y,w,h,radius);
    cairo_fill(c);
}

static void pencil(cairo_t *c, int x, int y, int x2, int y2) {
    cairo_move_to(c,x,y);
    cairo_line_to(c,x2,y2);
}

static void panel_icon(cairo_t *c, int x, int y, PanelPage i, unsigned ink) {
    cairo_save(c);
    cairo_translate(c,x,y);
    cairo_set_line_width(c,2.8);
    color(c,ink);
    switch (i) {
    case PANEL_HOME:
        for (int j=0;j<4;j++)
            carplay_rounded(c,j%2?9:-9,j<2?-9:9,13,13,3);
        cairo_fill(c);
        break;
    case PANEL_PHONES:
        carplay_rounded(c,0,0,22,34,5);
        pencil(c,-3,12,3,12);
        break;
    case PANEL_SOUND:
        cairo_set_line_width(c,3.4);
        for (int j=-2;j<=2;j++) {
            int a=j==0?16:abs(j)==1?10:5;
            pencil(c,j*7,-a,j*7,a);
        }
        break;
    case PANEL_DISPLAY:
        carplay_rounded(c,0,-2,34,24,5);
        pencil(c,-7,15,7,15);
        break;
    case PANEL_HOTSPOT:
        for (int j=0;j<3;j++) {
            cairo_new_sub_path(c);
            cairo_arc(c,0,13,9+j*8,-.373*tau,-.127*tau);
        }
        cairo_stroke(c); disc(c,0,12,2.5,ink);
        break;
    case PANEL_ADVANCED:
        for(int j=-1;j<=1;j++) {
            int v=j?6:-6;
            pencil(c,-15,j*12,v-4,j*12);
            pencil(c,v+4,j*12,15,j*12);
            cairo_new_sub_path(c);
            cairo_arc(c,v,j*12,4,0,tau);
        }
        break;
    case PANEL_DIAGNOSTICS:
        pencil(c,-17,1,-9,1);
        cairo_line_to(c,-4,-13); cairo_line_to(c,3,13); cairo_line_to(c,9,1);
        cairo_line_to(c,17,1);
        break;
    default: break;
    }
    cairo_stroke(c);
    cairo_restore(c);
}

// The group insets are outside the row bounds, leaving room for the
// trailing controls without reducing their touch area.
static void panel_group(Panel *p,int top,int bottom) {
    if (p->c) box(p->c,p->left-22,(top+bottom)/2,p->right-p->left+44,bottom-top,26,p->group);
}

static void option(Panel *p,int x,int y,int w,const char *value,SettingsAction action,bool primary) {
    bool enabled=action!=SETTINGS_DISABLED;
    if (enabled) target(p,x,y,w,72,action);
    if (!p->c) return;
    bool filled=primary && enabled;
    box(p->c,x,y,w,64,32,filled?0x1670ce:p->tray);
    unsigned ink=filled?0xfefefe:INK;
    if (action>=SETTINGS_FORGET && action<SETTINGS_DISCOVER) ink=p->s->dark?0xff6966:0xd3342c;
    color(p->c,enabled?ink:MUTED);
    carplay_label(p->c,value,x+w/2,y,24,filled);
}

static void row_text(Panel *p,int y,const char *name,const char *desc) {
    if (!p->c) return;
    label(p->c,name,p->left+6,y-(desc?17:0),29,false,INK);
    if (desc) label(p->c,desc,p->left+6,y+24,22,false,SECONDARY);
}

static void rule(Panel *p,int y) {
    if (!p->c) return;
    color(p->c,p->line);
    cairo_rectangle(p->c,p->left+6,y,p->right-p->left+16,1);
    cairo_fill(p->c);
}

static void toggle_row(Panel *p,int y,const char *title,const char *sub,bool value,
                       SettingsAction a,ToggleState state) {
    int x=p->right-96;
    row_text(p,y,title,sub);
    bool disabled = a == SETTINGS_DISABLED || state != TOGGLE_READY;
    if (!disabled) target(p,p->left,y,p->right-p->left,86,a);
    if (!p->c) return;
    if (disabled) {
        label(p->c,settings_toggle_label(state),x,y,22,false,MUTED);
        return;
    }
    box(p->c,x,y,92,54,27,value?0x32bf70:p->s->dark?0x48484b:0xd9d9de);
    disc(p->c,x+(value?65:27),y,23,0xfefefe);
}

static void profile_target_label(const AllPlaySettings *s, char *out, size_t n) {
    if (s->profile > 0) {
        const char *phone = NULL;
        for (size_t i = 0; i < s->devices.count; ++i) {
            if ((s->devices.items[i].flags & DEVICE_ACTIVE) && *s->devices.items[i].name) {
                phone = s->devices.items[i].name;
                break;
            }
        }
        char safe[96];
        if (phone && device_copy_name(safe, sizeof safe, phone))
            snprintf(out, n, "当前对象：%s", safe);
        else
            snprintf(out, n, "当前对象：当前已连接手机");
    } else {
        snprintf(out, n, "当前对象：默认模板（仅用于新连接手机）");
    }
}

static void choices(Panel *p,int y,int w,int active,int count,const char *const *items,
                    SettingsAction first) {
    int x=p->right-w-6;
    if(p->c) box(p->c,x,y,w,72,36,p->tray);
    for(int i=0; i<count; ++i) {
        int l=x+i*w/count, r=x+(i+1)*w/count;
        SettingsAction a=first+i;
        if(first==SETTINGS_EXPAND)
            a=i==active ? SETTINGS_DISABLED : width_action(p->s->layout_flags);
        target(p,l,y,r-l,80,a);
        if(!p->c) continue;
        if (i==active) {
            cairo_set_source_rgba(p->c,0,0,0,.11);
            carplay_rounded(p->c,(l+r)/2,y+2,r-l-8,64,32);
            cairo_fill(p->c);
            box(p->c,l+5,y,r-l-10,62,31,p->button);
        }
        color(p->c,i==active?INK:a==SETTINGS_DISABLED?MUTED:SECONDARY);
        carplay_label(p->c,items[i],(l+r)/2,y,24,i==active);
    }
}

static void connection(Panel *p) {
    cairo_t *c=p->c;
    const AllPlaySettings *s=p->s;
    const DriveStatus *d=&s->live;
    int x=p->left+116, r=p->right;
    target(p,p->left-22,210,r-p->left+44,208,SETTINGS_TAB+PANEL_PHONES);
    if (!c) return;
    panel_group(p,106,314);
    bool connected=d->stamp && d->stage==2 && !d->paused;
    const char *title="手机连接";
    const char *status=!d->stamp ? "等待接收器" : d->paused ? "自动连接已暂停" :
        connected ? "已连接" : d->stage==3 ? "画面异常" :
        d->stage==1 ? "正在连接" : !s->bluetooth.on ? "蓝牙已关闭" :
        !s->hotspot.on ? "热点已关闭" : "等待 iPhone 连接";
    color(c,MUTED);
    cairo_set_line_width(c,4);
    pencil(c,r-18,200,r-8,210);
    cairo_line_to(c,r-18,220);
    cairo_stroke(c);
    for (size_t i=0; connected && i<s->devices.count; i++)
        if (s->devices.items[i].flags&DEVICE_ACTIVE) {
            if (*s->devices.items[i].name) title=s->devices.items[i].name;
            break;
        }
    if (connected && s->prefs.cards && d->cards.instruction[0]) {
        const DriveCards *nav=&d->cards;
        int textWidth=r-x-44;
        color(c,p->accent);
        cairo_move_to(c,p->left+56,179);
        cairo_rel_line_to(c,24,54); cairo_rel_line_to(c,-24,-12);
        cairo_rel_line_to(c,-24,12); cairo_fill(c);
        char hint[90]="导航中";
        if (nav->next_m>=0) snprintf(hint,sizeof hint,"前方 %d 米",nav->next_m);
        label(c,hint,x,148,23,true,p->accent);
        panel_text(c,nav->instruction,x,194,textWidth,30,INK);
        panel_text(c,nav->lane,x,238,textWidth,22,INK);
        if (nav->remaining_m>=0 && nav->remaining_s>=0) {
            snprintf(hint,sizeof hint,"剩余 %.1f km  ·  约 %d 分钟",nav->remaining_m/1000.,(nav->remaining_s+59)/60);
            label(c,hint,x,287,22,false,INK);
        }
        return;
    }
    phone_portrait(c,p->left+51,210,132);
    panel_text(c,title,x,181,r-x-58,37,INK);
    disc(c,x+7,244,7,connected?0x32bf70:MUTED);
    label(c,status,x+27,243,25,false,SECONDARY);
}

static void playback(Panel *p,int y) {
    const AllPlaySettings *s=p->s;
    cairo_t *c=p->c;
    bool playing=s->live.stage==2 && !s->live.paused;
    const DriveCards *d=&s->live.cards;
    const char *status = !playing ? "未连接" :
        s->live.music==DRIVE_MUSIC_PLAYING ? "CarPlay 正在播放" :
        s->live.music==DRIVE_MUSIC_UNAVAILABLE ? "等待原车状态恢复" :
        s->live.music==DRIVE_MUSIC_WAITING ? "请打开并暂停原车音乐" :
        s->live.music==DRIVE_MUSIC_HELD ? "原车音源优先" :
        s->live.music==DRIVE_MUSIC_MUTED ? "投屏已静音" :
        s->live.music==DRIVE_MUSIC_ERROR ? "音频输出已暂停" : "暂无音乐输出";
    if (c) {
        panel_group(p,y-53,y+53);
        int x=p->left+9;
        if (s->prefs.cards && d->title[0] && playing) {
            if (s->live.art) {
                cairo_surface_t *cover=cairo_image_surface_create_for_data((unsigned char*)s->art,
                    CAIRO_FORMAT_RGB24,DRIVE_ART,DRIVE_ART,DRIVE_ART*4);
                cairo_save(c);
                carplay_rounded(c,x+31,y,74,74,13); cairo_clip(c);
                cairo_set_source_surface(c,cover,x-9,y-40);
                cairo_paint(c);
                cairo_restore(c);
                cairo_surface_destroy(cover);
                x+=88;
            }
            panel_text(c,d->title,x,y-15,p->right-x-327,24,INK);
            char caption[180];
            if (d->duration_ms && (s->live.music==DRIVE_MUSIC_PLAYING || s->live.music==DRIVE_MUSIC_IDLE)) {
                unsigned pos=d->elapsed_ms/1000, total=d->duration_ms/1000;
                snprintf(caption,sizeof caption,"%s%u:%02u / %u:%02u%s%s",
                         d->playback==2?"已暂停 · ":"",pos/60,pos%60,total/60,total%60,
                         d->artist[0]?" · ":"",d->artist);
                double width = p->right-x-327;
                if (width>0) {
                    color(c,SECONDARY);
                    cairo_rectangle(c,x,y+39,width,2); cairo_fill(c);
                    color(c,INK);
                    cairo_rectangle(c,x,y+39,width*(d->elapsed_ms>=d->duration_ms ? 1. : (double)d->elapsed_ms/d->duration_ms),2);
                    cairo_fill(c);
                }
            } else snprintf(caption,sizeof caption,"%s%s%s",status,d->artist[0]?" · ":"",d->artist);
            panel_text(c,caption,x,y+18,p->right-x-327,19,SECONDARY);
        } else {
            panel_icon(c,x+25,y,PANEL_SOUND,playing?INK:MUTED);
            label(c,"媒体控制",x+75,y-15,25,false,playing?INK:MUTED);
            label(c,status,x+75,y+18,19,false,SECONDARY);
        }
    }
    for (int i=0;i<3;i++) {
        int x=p->right-256+96*i;
        if(playing) target(p,x-46,y,92,100,SETTINGS_PREV_TRACK+i);
        if (!c) continue;
        color(c,playing?INK:MUTED);
        cairo_save(c); cairo_translate(c,x,y);
        if (i==1) {
            cairo_move_to(c,-19,-15); cairo_line_to(c,1,0); cairo_line_to(c,-19,15); cairo_close_path(c);
            cairo_rectangle(c,6,-14,5,28); cairo_rectangle(c,16,-14,5,28);
        } else {
            cairo_scale(c,i==0?-1:1,1);
            cairo_move_to(c,-13,-14); cairo_line_to(c,7,0); cairo_line_to(c,-13,14); cairo_close_path(c);
            cairo_rectangle(c,8,-14,5,28);
        }
        cairo_fill(c); cairo_restore(c);
    }
}

static void home_page(Panel *p) {
    const AllPlaySettings *s=p->s;
    const char *car_sub = s->car_audio.error ? s->car_audio.error :
        s->car_audio.state < 0 ? "音频控制服务不可用" : NULL;
    connection(p);
    panel_group(p,338,816);
    toggle_row(p,400,"车机声音",car_sub,s->car_audio.state>0,car_audio_action(s),
               settings_confirmed_state(&s->car_audio));
    rule(p,457);
    row_text(p,518,"窗口大小",NULL);
    if(s->layout_flags & ALLPLAY_CONTROLS)
        choices(p,518,312,!!(s->layout_flags & ALLPLAY_WIDE),2,(const char*[]){"分屏","全屏"},SETTINGS_EXPAND);
    else if(p->c) label(p->c,"暂不可用",p->right-126,518,24,false,MUTED);
    rule(p,579);
    row_text(p,640,"外观",NULL);
    choices(p,640,424,s->prefs.theme,3,(const char*[]){"跟随车辆","浅色","深色"},SETTINGS_THEME);
    rule(p,701);
    toggle_row(p,761,"连接后自动打开",NULL,s->prefs.auto_open,SETTINGS_AUTO_OPEN,TOGGLE_READY);
    playback(p,887);
}

static void phones_page(Panel *p) {
    const AllPlaySettings *s=p->s;
    const PairedDevices *list=visible_devices(s);
    bool scan=searching(s), waiting=scan && s->search.requested[0];
    int l=p->left, r=p->right;
    cairo_t *c=p->c;
    bool bt_busy = s->bluetooth.pending || s->bluetooth.wait_until != 0;
    bool ap_busy = s->hotspot.pending || s->hotspot.wait_until != 0;
    const char *bt = bt_busy ? "切换中" :
        s->bluetooth.error ? s->bluetooth.error :
        s->radios.hci==HCI_MISSING ? "未检测到蓝牙设备" :
        s->bluetooth.unknown ? "状态未知" : "已配对的手机靠近时自动重连";
    const char *ap = ap_busy ? "切换中" :
        s->hotspot.error ? s->hotspot.error :
        s->hotspot.unknown ? "状态未知" : s->radios.wifi==WIFI_READY ? "热点已就绪" :
        s->radios.wifi==WIFI_MISSING ? "无可用热点设备" : "为无线投屏提供连接";
    panel_group(p,99,347);
    toggle_row(p,161,"投屏蓝牙",bt,s->bluetooth.on,
               bt_busy ? SETTINGS_DISABLED : SETTINGS_BLUETOOTH,
               bt_busy ? TOGGLE_PENDING : TOGGLE_READY);
    rule(p,223);
    toggle_row(p,284,"Wi-Fi 热点",ap,s->hotspot.on,
               ap_busy ? SETTINGS_DISABLED : SETTINGS_HOTSPOT,
               ap_busy ? TOGGLE_PENDING : TOGGLE_READY);
    if (c) label(c,scan?"搜索新手机":"已配对的手机",l+6,397,26,true,INK);
    if (scan || can_discover(s))
        option(p,r-176,397,176,scan?"取消搜索":"配对新手机",scan?SETTINGS_CANCEL_SEARCH:SETTINGS_DISCOVER,true);
    if (pages(s)>1) {
        char n[24];
        snprintf(n,sizeof n,"%u / %u",(unsigned)s->page+1,(unsigned)pages(s));
        if (c) {
            arrow(c,r-387,397,-9,s->page>0);
            arrow(c,r-239,397,9,s->page+1<pages(s));
            color(c,INK); carplay_label(c,n,r-313,397,22,false);
        }
        if(s->page) target(p,r-422,397,70,70,SETTINGS_PREVIOUS);
        if(s->page+1<pages(s)) target(p,r-274,397,70,70,SETTINGS_NEXT);
    }
    size_t start=s->page*SETTINGS_ROWS;
    size_t count=list->count>start ? list->count-start : 0;
    if (count>SETTINGS_ROWS) count=SETTINGS_ROWS;
    panel_group(p,440,count?440+(int)count*103:668);
    if (!list->count && c) {
        const char *hint=scan?(list->ready||s->search.wait_until?"正在搜索附近的手机…":"未找到手机，请返回重试"):
            s->devices_available?"暂无已配对的手机":"暂时无法读取设备列表";
        color(c,SECONDARY); carplay_label(c,hint,(l+r)/2,554,26,false);
    }
    for(int i=0;i<SETTINGS_ROWS;i++) {
        size_t index=s->page*SETTINGS_ROWS+i;
        if (index>=list->count) break;
        const PairedDevice *d=&list->items[index];
        unsigned f=d->flags;
        bool active=f&DEVICE_ACTIVE;
        bool primary=!strcmp(d->id,s->prefs.primary) && !strcmp(s->prefs.adapter,s->devices.adapter);
        int y=491+i*103;
        if (c) {
            const char *state=active?"投屏已连接":f&DEVICE_BLOCKED?"已阻止":
                f&DEVICE_REMOVING?"取消配对中":f&DEVICE_REMOVE_FAILED?"取消配对失败":
                f&DEVICE_CONNECT_FAILED?"连接失败":f&DEVICE_CONNECTING?"正在连接":
                scan?(waiting?"等待确认":"附近的手机"):!(f&DEVICE_IAP)?"无车载投屏服务":
                f&DEVICE_CONNECTED?"蓝牙已连接":"未连接";
            char detail[100];
            snprintf(detail,sizeof detail,"%s  ·  %.2s:%.2s",state,d->id+12,d->id+15);
            panel_icon(c,l+23,y,PANEL_PHONES,active?p->accent:SECONDARY);
            device_name(c,d,l+62,y-17,r-l-(scan?474:617),false);
            label(c,detail,l+62,y+22,21,false,active?CONNECTED:SECONDARY);
        }
        if (scan) option(p,r-137,y,137,"配对",can_pair(s,d)?SETTINGS_PAIR+i:SETTINGS_DISABLED,true);
        else {
            if (f&DEVICE_IAP) {
                bool manual=(f&DEVICE_MANUAL_ONLY)!=0;
                option(p,r-538,y,131,manual?"仅手动":"自动回连",SETTINGS_AUTO_LINK+i,false);
            }
            option(p,r-397,y,131,primary?"主力手机":"设为主力",SETTINGS_PRIMARY+i,primary);
            if (!active) {
                bool change=switching_possible(s,d);
                option(p,r-256,y,108,change?"切换":"连接",can_connect(s,d)||change?SETTINGS_CONNECT+i:SETTINGS_DISABLED,change);
                option(p,r-138,y,138,"取消配对",can_forget(d)?SETTINGS_FORGET+i:SETTINGS_DISABLED,false);
            }
        }
        if (i<2 && index+1<list->count) rule(p,y+51);
    }
    if (scan && c) {
        label(c,waiting?"请在 iPhone 上确认配对并允许使用车载投屏。":"请打开 iPhone 的蓝牙设置，在车机上选择手机。",l,793,22,false,SECONDARY);
    } else if (!scan) {
        option(p,l,823,(r-l)/2-10,"重新连接",SETTINGS_RECONNECT,false);
        option(p,(l+r)/2+10,823,(r-l)/2-10,s->live.paused?"恢复自动连接":"暂时断开",
               s->live.paused?SETTINGS_RESUME:SETTINGS_PAUSE,false);
    }
}

static void volume_row(Panel *p, int y, const char *name, int value, SettingsAction down) {
    int x=p->right-451;
    row_text(p,y,name,NULL);
    if(p->c) {
        char amount[12];
        snprintf(amount,sizeof amount,"%d%%",value);
        box(p->c,x+85,y,191,8,4,p->tray);
        if(value) box(p->c,x+85,y,191*value/100,8,4,p->accent);
        label(p->c,amount,x+293,y,23,true,INK);
    }
    option(p,x,y,66,"−",value>=10?down:SETTINGS_DISABLED,false);
    option(p,p->right-72,y,66,"+",value<=90?down+1:SETTINGS_DISABLED,false);
}

static void sound_page(Panel *p) {
    const AllPlaySettings *s=p->s;
    const struct PhoneProfile *f=&s->prefs.phones[s->profile];
    const char *car_sub = s->car_audio.error ? s->car_audio.error :
        s->car_audio.state < 0 ? "音频控制服务不可用" : NULL;
    panel_group(p,99,406);
    panel_group(p,424,727);
    toggle_row(p,154,"车机声音",car_sub,s->car_audio.state>0,car_audio_action(s),
               settings_confirmed_state(&s->car_audio));
    rule(p,208);
    row_text(p,242,"播放模式",NULL);
    static const char *const modes[]={"全部播放","提示优先","媒体优先","静音投屏","智能混音"};
    choices(p,310,p->right-p->left-12,f->audio,5,modes,SETTINGS_MIX);
    static const char *const notes[]={"播放媒体、导航提示和主路语音。","关闭媒体音乐，保留提示和主路语音。",
        "关闭独立提示音，保留媒体与主路语音。","保持投屏连接，关闭投屏声音。","导航提示响起时暂时降低媒体音量。"};
    if (p->c) label(p->c,notes[f->audio],p->left+6,375,22,false,SECONDARY);
    const char *focus = s->live.stage != 2 ? "未连接时控制原车" :
        s->live.wheel_target == DRIVE_WHEEL_CAR ? "当前控制原车" :
        s->live.wheel_target == DRIVE_WHEEL_CARPLAY ? "当前控制 CarPlay" : "等待方向盘连接";
    row_text(p,477,"方向盘媒体键",focus);
    choices(p,477,546,s->wheel_mode,DRIVE_WHEEL_COUNT,
            (const char*[]){"自动跟随","始终原车","始终 CarPlay"},SETTINGS_WHEEL);
    rule(p,531);
    volume_row(p,579,"媒体音量",f->media,SETTINGS_MEDIA_DOWN);
    rule(p,627);
    volume_row(p,677,"提示音量",f->prompt,SETTINGS_PROMPT_DOWN);
    playback(p,803);
}

static void display_page(Panel *p) {
    const AllPlaySettings *s=p->s;
    const struct PhoneProfile *f=&s->prefs.phones[s->profile];
    panel_group(p,94,248);
    panel_group(p,262,642);
    panel_group(p,660,864);
    row_text(p,157,"画面模式",NULL);
    choices(p,157,441,f->performance,3,(const char*[]){"自动","流畅","低负载"},SETTINGS_PERFORMANCE);
    if (p->c) label(p->c,((const char*[]){"根据渲染耗时调节刷新频率，触摸时优先响应。",
       "尝试 GPU 双缓冲，增加约 8 MiB 显存占用。","减少非交互时的刷新次数，触摸时临时提速。"})[f->performance],
       p->left+6,221,22,false,SECONDARY);
    row_text(p,308,"窗口记忆",NULL);
    choices(p,308,441,f->width,3,(const char*[]){"跟随全局","分屏","全屏"},SETTINGS_WIDTH);
    rule(p,355);
    toggle_row(p,401,"上车恢复窗口",NULL,s->auto_restore,SETTINGS_AUTO_RESTORE,TOGGLE_READY);
    rule(p,447);
    toggle_row(p,497,"固定窗口大小","固定全屏可能遮挡原车警示",s->fixed_size,SETTINGS_FIXED_SIZE,TOGGLE_READY);
    rule(p,547);
    row_text(p,594,"恢复全屏延时",NULL);
    option(p,p->right-263,594,72,"−",s->restore_seconds>ALLPLAY_RESTORE_MIN_SECONDS?SETTINGS_DELAY_DECREASE:SETTINGS_DISABLED,false);
    option(p,p->right-78,594,72,"+",s->restore_seconds<ALLPLAY_RESTORE_MAX_SECONDS?SETTINGS_DELAY_INCREASE:SETTINGS_DISABLED,false);
    if(p->c) {
        char seconds[24];
        snprintf(seconds,sizeof seconds,"%u 秒",s->restore_seconds);
        color(p->c,INK); carplay_label(p->c,seconds,p->right-134,594,24,true);
    }
    toggle_row(p,711,"全屏显示车速","全屏投屏时在左下角显示车速",s->show_speed,SETTINGS_SHOW_SPEED,TOGGLE_READY);
    rule(p,762);
    toggle_row(p,813,"显示辅助驾驶标签",
               s->show_speed ? "在车速下方显示 AP / TACC 状态" : "需先开启全屏显示车速",
               s->show_speed && s->assist_label,
               s->show_speed ? SETTINGS_ASSIST_LABEL : SETTINGS_DISABLED,
               s->show_speed ? TOGGLE_READY : TOGGLE_UNAVAILABLE);
}

static void hotspot_page(Panel *p) {
    const AllPlaySettings *s=p->s;
    cairo_t *c=p->c;
    int l=p->left,r=p->right;
    const char *status=s->sim_share.error ? s->sim_share.error :
        s->sim_share.state < 0 ? "共享服务不可用" :
        s->sim_share.state==SIM_SHARE_ACTIVE ? "已开启，连接的设备将消耗车载流量" :
        s->sim_share.state==SIM_SHARE_WAIT_AP ? "等待热点就绪" :
        s->sim_share.state==SIM_SHARE_WAIT_CELL ? "等待蜂窝网络" :
        s->sim_share.state==SIM_SHARE_ERROR ? "共享配置异常" : "开启后，连接的设备将消耗车载流量";
    panel_group(p,99,367);
    panel_group(p,391,593);
    toggle_row(p,163,"共享 SIM 流量",status,s->sim_share.state>0,confirmed_action(s,true),
               settings_confirmed_state(&s->sim_share));
    rule(p,230);
    toggle_row(p,298,"空闲时关闭共享","5 分钟未检测到连接时关闭",s->prefs.idle_share,
               SETTINGS_IDLE_SHARE,TOGGLE_READY);
    if (c) {
        char usage[64]="等待计量",month[48],clients[32]="未知";
        snprintf(month,sizeof month,"%.1f MiB",s->prefs.month_bytes/1048576.);
        if(s->valid_usage) snprintf(usage,sizeof usage,"%.1f MiB",s->session_bytes/1048576.);
        if(s->neighbors>=0) snprintf(clients,sizeof clients,"约 %d 台",s->neighbors);
        const char *const names[]={"热点设备","本次共享","本月共享"};
        const char *const values[]={clients,usage,month};
        for (int i=0;i<3;i++) {
            int x=l+6+(r-l)*i/3;
            label(c,names[i],x,435,22,false,SECONDARY);
            label(c,values[i],x,487,29,true,INK);
        }
        label(c,"设备数与流量为估算值，重启或断线可能漏计。",l+6,554,21,false,SECONDARY);
    }
    if (*s->hotspot_info.value.ssid) {
        if (c) {
            panel_text(c,s->hotspot_info.value.ssid,l+6,636,r-l-18,26,INK);
            if (s->reveal) {
                cairo_save(c);
                cairo_translate(c,l,686);
                cairo_scale(c,(r-l)/1030.,1);
                hotspot_detail(c,0,"密码",s->hotspot_info.value.password);
                cairo_restore(c);
            }
        }
        option(p,l,780,(r-l)/2-8,s->reveal?"隐藏密码":"显示密码",SETTINGS_REVEAL,false);
        option(p,(l+r)/2+8,780,(r-l)/2-8,"扫码连接",SETTINGS_SHOW_QR,true);
    }
}

static void update_page(Panel *p) {
    const AllPlaySettings *s=p->s;
    const struct UpdateDisplay *u=&s->update;
    int f=u->flags, l=p->left, w=(p->right-l-24)/3;
    bool online=(f&128)!=0, available=(f&16)!=0, ready=(f&32)!=0, busy=(f&256)!=0;
    ToggleState toggle_state = !online ? TOGGLE_UNAVAILABLE : busy ? TOGGLE_PENDING : TOGGLE_READY;
    bool action_ready = online && !busy;
    char version[128], last[100]="尚未检查";
    snprintf(version,sizeof version,"当前 " ALLPLAY_VERSION);
    if(u->build>0) snprintf(version,sizeof version,"当前 " ALLPLAY_VERSION "    最新 %s (#%d)",u->version,u->build);
    time_t stamp=u->checked;
    struct tm tm;
    if(stamp>0 && localtime_r(&stamp,&tm)) strftime(last,sizeof last,"上次检查  %m-%d %H:%M",&tm);
    panel_group(p,98,346);
    row_text(p,152,version,u->status[0]?u->status:"更新服务不可用，请检查完整包");
    if(p->c && u->notes[0]) label(p->c,u->notes,l+6,228,22,false,SECONDARY);
    option(p,l,294,w,"检查更新",action_ready?SETTINGS_CHECK:SETTINGS_DISABLED,false);
    option(p,l+w+12,294,w,ready?(s->update_confirm==SETTINGS_INSTALL?"确认安装":"安装更新"):"下载更新",
           action_ready&&available?(ready?SETTINGS_INSTALL:SETTINGS_DOWNLOAD):SETTINGS_DISABLED,true);
    option(p,l+2*w+24,294,w,"忽略此版本",action_ready&&available?SETTINGS_IGNORE:SETTINGS_DISABLED,false);
    panel_group(p,364,750);
    toggle_row(p,416,"自动检查更新",last,f&1,action_ready?SETTINGS_AUTOCHECK:SETTINGS_DISABLED,toggle_state);
    rule(p,464);
    toggle_row(p,511,"自动下载更新","空闲时下载安装包",f&2,action_ready?SETTINGS_AUTODOWNLOAD:SETTINGS_DISABLED,toggle_state);
    rule(p,559);
    toggle_row(p,607,"自动安装更新","仅在 P 挡静止且无投屏时安装，下次启动生效",f&4,action_ready?SETTINGS_AUTOINSTALL:SETTINGS_DISABLED,toggle_state);
    rule(p,655);
    toggle_row(p,702,"体验版通道",f&8?"跟随主分支构建":"仅接收稳定版",f&8,action_ready?SETTINGS_CHANNEL:SETTINGS_DISABLED,toggle_state);
    option(p,l,812,w+60,s->update_confirm==SETTINGS_ROLLBACK?"确认回退":"回退上一版本",action_ready&&(f&64)?SETTINGS_ROLLBACK:SETTINGS_DISABLED,false);
}
static void advanced_page(Panel *p) {
    const AllPlaySettings *s=p->s;
    if(s->update_open) { update_page(p); return; }
    const char *va_sub = s->ota_hook == ALLPLAY_HOOK_DETACH_FAILED ? "车机拦截已停用，但 Hook 未完全卸载" :
        s->va_block.error ? s->va_block.error :
        s->va_block.state < 0 ? "屏蔽服务不可用" :
        s->va_block.state > 0 && s->ota_hook == ALLPLAY_HOOK_FAILED ? "域名已屏蔽，但车机弹窗拦截 Hook 失败" :
        s->va_block.state > 0 && s->ota_hook == ALLPLAY_HOOK_PARTIAL ? "域名已屏蔽，车机拦截部分生效" :
        s->va_block.state > 0 && s->ota_hook == ALLPLAY_HOOK_ACTIVE ? "域名与车机弹窗拦截均已生效" : NULL;
    const char *geo_sub = s->geofence_error ? s->geofence_error :
        s->geofence && s->geofence_hook == ALLPLAY_HOOK_ACTIVE ? "底层 Hook 已生效" : NULL;
    const bool aec_avail = (s->live.capabilities & DRIVE_CAP_ATOM_VOICE) != 0;
    const char *aec_sub = aec_avail ? "48 kHz 语音采集启用 WebRTC 回声消除与降噪，下次语音生效" :
        s->live.stamp ? "当前构建未包含 WebRTC 语音处理" : "等待接收器就绪";
    option(p,p->right-252,720,248,"软件更新",SETTINGS_UPDATE,false);
    panel_group(p,96,622);
    toggle_row(p,148,"导航与音乐卡片","重新连接后订阅手机提供的信息",s->prefs.cards,SETTINGS_CARDS,TOGGLE_READY);
    rule(p,200);
    toggle_row(p,252,"屏蔽 OTA 更新",va_sub,s->va_block.state>0,confirmed_action(s,false),
               settings_confirmed_state(&s->va_block));
    rule(p,304);
    toggle_row(p,356,"解除服务模式地理围栏",geo_sub,
               s->geofence && s->geofence_hook != ALLPLAY_HOOK_FAILED,
               SETTINGS_GEOFENCE,s->geofence_hook == ALLPLAY_HOOK_DETACH_FAILED ? TOGGLE_PENDING : TOGGLE_READY);
    rule(p,408);
    toggle_row(p,460,"语音采集失败自动重试","非通话语音打开或采集失败时最多重试 2 次",
               s->voice_recovery,SETTINGS_VOICE_RECOVERY,TOGGLE_READY);
    rule(p,512);
    toggle_row(p,564,"通话回声消除与降噪",aec_sub,
               aec_avail && s->atom_aec,
               aec_avail ? SETTINGS_ATOM_AEC : SETTINGS_DISABLED,
               aec_avail ? TOGGLE_READY : TOGGLE_UNAVAILABLE);
    if (p->c) {
        label(p->c,BM_CARPLAY_NAME,p->left+6,700,26,true,INK);
        label(p->c,"版本 " ALLPLAY_VERSION,p->left+6,748,23,false,SECONDARY);
    }
}

static void diagnostic_page(Panel *p) {
    const AllPlaySettings *s=p->s;
    const DriveStatus *d=&s->live;
    int l=p->left,r=p->right;
    panel_group(p,99,542);
    panel_group(p,563,665);
    if(p->c) {
        char fps[48]="暂无样本",resource[88],text[100];
        if (s->fps_known) snprintf(fps,sizeof fps,"%d FPS",s->last_fps);
        snprintf(resource,sizeof resource,"CPU %d%%   ·   RSS %d MiB",d->cpu,d->rss);
        char bt[36]="蓝牙状态未知";
        if (s->radios.hci>=0) snprintf(bt,sizeof bt,"蓝牙 hci%d",s->radios.hci);
        else if (s->radios.hci==HCI_MISSING) strcpy(bt,"无蓝牙设备");
        snprintf(text,sizeof text,"%s   ·   %s",bt,*s->network.ifname?s->network.ifname:"热点未就绪");
        static const char *paths[]={"待机","回读","VAAPI","DRI3"};
        const char *keys[]={"渲染路径","最近活跃帧率","接收器","无线接口"};
        const char *values[]={paths[d->path],fps,resource,text};
        for(int i=0;i<4;i++) {
            if (i) rule(p,100+i*91);
            row_text(p,145+i*91,keys[i],NULL);
            panel_text(p->c,values[i],r-352,145+i*91,350,23,SECONDARY);
        }
        label(p->c,"设置打开时会暂停投屏画面刷新，音频继续播放。",l+6,503,21,false,SECONDARY);
    }
    toggle_row(p,613,"投屏时显示调试信息",NULL,s->show_stats,SETTINGS_STATS,TOGGLE_READY);
    option(p,l,728,(r-l)/2-10,"恢复画面",d->stage>=2?SETTINGS_REPAIR_FRAME:SETTINGS_DISABLED,false);
    option(p,(l+r)/2+10,728,(r-l)/2-10,"恢复声音",d->stage>=2?SETTINGS_REPAIR_AUDIO:SETTINGS_DISABLED,false);
    option(p,l,819,r-l,"保存诊断报告",SETTINGS_REPORT,true);
}

#include "connection_home.h"

static SettingsAction panel_layout(cairo_t *c,const AllPlaySettings *s,int w,int h,double x,double y) {
    Dock dock=dock_layout(w,h);
    int extra=87-dock.x;
    Panel p={.c=c,.s=s,.x=x,.y=y,.left=204-extra,.right=1119+extra,
             .group=s->dark?0x202327:0xfefefe,
             .accent=s->dark?0x55adff:0x0072ed,.line=s->dark?0x393c40:0xdadbe1,
             .tray=s->dark?0x35393e:0xe5e8ec,.button=s->dark?0x5f646b:0xfefefe,
             .hit=SETTINGS_DISABLED};
    static const char *const titles[PANEL_COUNT]={"快捷控制","手机连接","声音","显示","热点共享","高级设置","运行诊断"};
    draw_dock(&p,dock);
    if (settings_home_visible(s)) {
        connection_home(&p);
        return p.hit;
    }
    if (c) {
        label(c,s->update_open?"软件更新":titles[s->tab],p.left-19,51,40,true,INK);
        if (s->tab==PANEL_HOME && !s->mfi_missing && s->live.connected_since && s->live.stage==2) {
            char duration[72];
            long long min=(s->live.stamp-s->live.connected_since)/60000;
            if (min<1) strcpy(duration,"刚刚连接");
            else snprintf(duration,sizeof duration,"已连接 %lld 分钟",min);
            label(c,duration,p.right-178,58,21,false,SECONDARY);
        } else if (s->tab==PANEL_SOUND || s->tab==PANEL_DISPLAY) {
            char target_text[160];
            profile_target_label(s, target_text, sizeof target_text);
            panel_text(c, target_text, p.left + 100, 56, p.right - p.left - 106, 21,
                       s->profile > 0 ? p.accent : SECONDARY);
        }
    }
    switch(s->tab) {
    case PANEL_HOME: home_page(&p); break;
    case PANEL_PHONES: phones_page(&p); break;
    case PANEL_SOUND: sound_page(&p); break;
    case PANEL_DISPLAY: display_page(&p); break;
    case PANEL_HOTSPOT: hotspot_page(&p); break;
    case PANEL_ADVANCED: advanced_page(&p); break;
    case PANEL_DIAGNOSTICS: diagnostic_page(&p); break;
    default: break;
    }
    if (c && s->tab!=PANEL_HOME && s->notice)
        label(c,s->notice,p.left+6,897,22,false,p.accent);
    if (c && s->mfi_missing && (s->tab==PANEL_HOME || s->tab==PANEL_PHONES))
        label(c,"缺少 MFi 认证",p.right-190,58,22,true,FAILED);
    return p.hit;
}

static SettingsAction panel_hit(const AllPlaySettings *s,int w,int h,double x,double y) {
    return panel_layout(NULL,s,w,h,x,y);
}
static void panel_draw(cairo_t *c,const AllPlaySettings *s,int w,int h) {
    panel_layout(c,s,w,h,-1,-1);
}
