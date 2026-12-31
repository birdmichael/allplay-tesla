#pragma once

// Shared by the native waiting surface and settings.
static void tint_stop(cairo_pattern_t *p,double t,unsigned rgb,double opacity) {
    cairo_pattern_add_color_stop_rgba(p,t,(rgb>>16)/255.,((rgb>>8)&255)/255.,(rgb&255)/255.,opacity);
}

static void gradient(cairo_t *c,double x,double y,double x2,double y2,unsigned a,unsigned b) {
    cairo_pattern_t *p=cairo_pattern_create_linear(x,y,x2,y2);
    tint_stop(p,0,a,1);
    tint_stop(p,1,b,1);
    cairo_set_source(c,p);
    cairo_pattern_destroy(p);
}

static void light_pool(cairo_t *c,int x,int y,int radius,unsigned rgb,double alpha) {
    cairo_pattern_t *p=cairo_pattern_create_radial(x,y,0,x,y,radius);
    tint_stop(p,0,rgb,alpha);
    tint_stop(p,.55,rgb,alpha*.38);
    tint_stop(p,1,rgb,0);
    cairo_set_source(c,p);
    cairo_paint(c);
    cairo_pattern_destroy(p);
}

// Local approximation for the receiver UI. The backdrop beneath the
// floating controls already contains only diffuse light. Keep the material
// independent of the shared video surface and avoid framebuffer readback.
static void glass(cairo_t *c,double x,double y,double w,double h,double r,bool dark) {
    cairo_save(c);
    for (int i=7;i>=1;--i) {
        carplay_rounded(c,x,y+i,w+2*i,h+2*i,r+i);
        cairo_set_source_rgba(c,.012,.024,.04,(8-i)*(dark?.006:.0025));
        cairo_fill(c);
    }
    carplay_rounded(c,x,y,w,h,r);
    cairo_pattern_t *p=cairo_pattern_create_linear(x-w/2,y-h/2,x+w/2,y+h/2);
    tint_stop(p,0,dark?0x939fab:0xfefefe,dark?.42:.90);
    tint_stop(p,.42,dark?0x57616e:0xf2f6fa,dark?.40:.69);
    tint_stop(p,1,dark?0x434955:0xfafcff,dark?.53:.80);
    cairo_set_source(c,p);
    cairo_pattern_destroy(p);
    cairo_fill_preserve(c);
    // Broad inner reflection and a narrow specular rim. Both are clipped
    // so the outer silhouette stays exactly within the hit geometry.
    cairo_clip_preserve(c);
    p=cairo_pattern_create_linear(x-w/2,y-h/2,x+w/2,y+h/2);
    tint_stop(p,0,0xffffff,.87);
    tint_stop(p,.24,0xf4faff,.22);
    tint_stop(p,.53,0xb8c4d2,.08);
    tint_stop(p,.80,0xe4efff,.26);
    tint_stop(p,1,0xffffff,.7);
    cairo_set_source(c,p);
    cairo_pattern_destroy(p);
    cairo_set_line_width(c,3.6);
    cairo_stroke_preserve(c);
    cairo_set_line_width(c,12);
    cairo_set_source_rgba(c,1,1,1,dark?.036:.21);
    cairo_stroke(c);
    cairo_restore(c);
}

static void wireless_symbol(cairo_t *c,int x,int y,double scale,unsigned ink) {
    cairo_save(c);
    cairo_translate(c,x,y);
    cairo_scale(c,scale,scale);
    color(c,ink);
    cairo_set_line_width(c,4);
    for (int i=0;i<3;i++) {
        cairo_new_sub_path(c);
        cairo_arc(c,0,13,10+9*i,-.373*tau,-.127*tau);
    }
    cairo_stroke(c);
    disc(c,0,13,3.5,ink);
    cairo_restore(c);
}

// Small device illustration in the connection summary.
static void phone_portrait(cairo_t *c,double x,double y,double height) {
    cairo_save(c);
    cairo_translate(c,x,y);
    cairo_scale(c,height/480.,height/480.);
    cairo_pattern_t *p=cairo_pattern_create_linear(-115,-240,115,240);
    tint_stop(p,0,0x8a9098,1);
    tint_stop(p,.12,0xe3e8ee,1);
    tint_stop(p,.32,0x7a838c,1);
    tint_stop(p,.66,0x41474e,1);
    tint_stop(p,.86,0xc8ccd1,1);
    tint_stop(p,1,0x616971,1);
    cairo_set_source(c,p);
    cairo_pattern_destroy(p);
    carplay_rounded(c,0,0,236,480,51);
    cairo_fill(c);
    color(c,0x050609);
    carplay_rounded(c,0,0,228,472,47);
    cairo_fill(c);
    cairo_save(c);
    carplay_rounded(c,0,0,213,457,40);
    cairo_clip(c);
    gradient(c,-85,-229,68,220,0x353e49,0x0c1015);
    cairo_paint(c);
    light_pool(c,39,-202,193,0xb5c9d6,.49);
    light_pool(c,-100,215,181,0x97b9d6,.38);
    cairo_restore(c);
    color(c,0x050607);
    carplay_rounded(c,0,-207,68,19,9.5);
    cairo_fill(c);
    wireless_symbol(c,0,0,2.1,0xf6f9fd);
    cairo_restore(c);
}
