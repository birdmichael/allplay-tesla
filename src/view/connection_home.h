#pragma once

// Both surfaces use the same 1180 x 940 logical panel. Only the spacing
// between dock items contracts when the host supplies a shorter viewport.
typedef struct {
    int x;
    double spacing;
} Dock;

enum { DOCK_SIZE, DOCK_FIRST, DOCK_EXIT=DOCK_FIRST+PANEL_COUNT };

static Dock dock_layout(int w,int h) {
    double scale=page_scale(w,h);
    int extra=(int)((w/scale-PAGE_W)/2);
    double spacing=h/(scale*1020.);
    return (Dock){87-(extra>300?300:extra),spacing<1?spacing:1};
}

static int dock_y(Dock d,int slot) {
    int offset=slot==DOCK_SIZE?-407:slot==DOCK_EXIT?407:-300+(slot-DOCK_FIRST)*99;
    return PAGE_H/2+(int)(offset*d.spacing);
}

static SettingsAction dock_action(const AllPlaySettings *s,int slot) {
    if (slot==DOCK_SIZE)
        return (s->layout_flags & ALLPLAY_CONTROLS) && !searching(s)
            ? width_action(s->layout_flags) : SETTINGS_DISABLED;
    if (slot==DOCK_EXIT) {
        if (!s->open) return SETTINGS_OPEN;
        return searching(s)?SETTINGS_CANCEL_SEARCH:SETTINGS_BACK;
    }
    return SETTINGS_TAB+slot-DOCK_FIRST;
}

static void draw_dock(Panel *p,Dock d) {
    cairo_t *c=p->c;
    const AllPlaySettings *s=p->s;
    if (c) {
        color(c,s->dark?0x0d1014:0xeff1f4);
        cairo_paint(c);
        light_pool(c,d.x-27,100,625,s->dark?0x788d9e:0xbdcedf,s->dark?.40:.8);
        light_pool(c,p->right-39,860,680,s->dark?0x607586:0xc8d8e5,s->dark?.24:.65);
        glass(c,d.x,PAGE_H/2,116,944*d.spacing,56,s->dark);
    }
    for (int i=DOCK_SIZE;i<=DOCK_EXIT;i++) {
        int y=dock_y(d,i);
        SettingsAction a=dock_action(s,i);
        target(p,d.x-54,y,108,92*d.spacing,a);
        if (!c) continue;
        if (i==DOCK_SIZE) {
            color(c,a==SETTINGS_DISABLED?MUTED:INK);
            width_icon(c,d.x,y,s->layout_flags & ALLPLAY_WIDE);
        } else if (i==DOCK_EXIT) {
            color(c,s->open?INK:SECTION);
            if (s->open) {
                cairo_set_line_width(c,4);
                pencil(c,d.x+7,y-15,d.x-8,y);
                cairo_line_to(c,d.x+7,y+15);
                cairo_stroke(c);
            } else gear_icon(c,d.x,y,.91);
        } else {
            PanelPage page=(PanelPage)(i-DOCK_FIRST);
            bool selected=s->open && page==s->tab;
            if (selected) disc(c,d.x,y,41,s->dark?0x606c78:0xfefefe);
            panel_icon(c,d.x,y,page,selected?INK:SECTION);
        }
    }
}

enum { HOME_CENTER=660, HOME_ACTION_Y=776 };

static int home_button_width(HomeState state) {
    return state==HOME_PAUSED?344:280;
}

static void connection_home(Panel *p) {
    static const struct { const char *title, *hint, *button; } copy[]={
        [HOME_WAIT]={"等待 iPhone 连接","已配对的 iPhone 会自动连接","管理手机"},
        [HOME_NEW]={"连接你的 iPhone","请先打开 iPhone 的蓝牙设置页面","配对手机"},
        [HOME_CONNECTING]={"正在连接 iPhone","请保持 iPhone 的蓝牙和 Wi-Fi 开启","管理手机"},
        [HOME_ERROR]={"无法显示投屏画面","请在手机列表中断开后重新连接","管理手机"},
        [HOME_PAUSED]={"自动连接已暂停","恢复后，已配对的 iPhone 会自动连接","恢复自动连接"}
    };
    HomeState state=home_state(p->s);
    int width=home_button_width(state);
    target(p,HOME_CENTER-width/2,HOME_ACTION_Y,width,96,
           state==HOME_PAUSED?SETTINGS_RESUME:SETTINGS_PHONES);
    cairo_t *c=p->c;
    if (!c) return;
    bool dark=p->s->dark;
    color(c,INK);
    carplay_label(c,BM_CARPLAY_NAME,HOME_CENTER,66,34,true);
    for (int j=0;j<4;j++) {
        cairo_set_line_width(c,2);
        if (dark) cairo_set_source_rgba(c,.72,.87,1,.26-j*.06);
        else cairo_set_source_rgba(c,.17,.34,.48,.31-j*.065);
        cairo_arc(c,HOME_CENTER,340,98+j*32,0,tau);
        cairo_stroke(c);
    }
    light_pool(c,HOME_CENTER,340,220,dark?0x8dbada:0x9bbedb,dark?.26:.50);
    wireless_symbol(c,HOME_CENTER,340,2.15,dark?0xfefefe:INK);
    color(c,INK);
    carplay_label(c,copy[state].title,HOME_CENTER,572,54,true);
    color(c,SECONDARY);
    carplay_label(c,copy[state].hint,HOME_CENTER,650,28,false);
    glass(c,HOME_CENTER,HOME_ACTION_Y,width,92,46,dark);
    color(c,INK);
    carplay_label(c,copy[state].button,HOME_CENTER,HOME_ACTION_Y,31,true);
}
