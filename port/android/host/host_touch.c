/* Android UI thread <-> guest engine. Never call guest code through JNI. */
#include <jni.h>
#include <pthread.h>
#include <math.h>
#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../../linux/include/halo_android_controls.h"
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned int held;
static unsigned long long until[20];
static float move_x, move_y, look_x, look_y;
static int mode;
static int aiming, zoomed, motion_enabled, motion_zoom_only, settings_open;
static float motion_yaw, motion_pitch;
static Uint64 mode_updated, motion_updated;
static uint32_t motion_consumed;
extern int host_bink_active(void);
static float volumes[3] = {1, 1, 1};
static float default_volumes[3] = {1, 1, 1};
static char audio_profile[512], audio_file[1024];
extern void host_android_path(int which, char *buffer, unsigned int size);
static void reset(void) {
    held = 0; move_x = move_y = look_x = look_y = 0;
    motion_yaw = motion_pitch = 0;
    for (int i=0;i<20;i++) until[i]=0;
}
JNIEXPORT void JNICALL Java_com_halo_decomp_HaloPort_nativeReset(JNIEnv *e,jclass c) {
    pthread_mutex_lock(&lock); reset(); pthread_mutex_unlock(&lock);
}
JNIEXPORT void JNICALL Java_com_halo_decomp_HaloPort_nativeAction(JNIEnv *e,jclass c,jint action,jboolean down) {
    if(action<0 || action>=20) return;
    pthread_mutex_lock(&lock);
    if(down) { held |= 1u<<action; until[action]=SDL_GetTicks()+80; }
    else held &= ~(1u<<action);
    pthread_mutex_unlock(&lock);
}
JNIEXPORT void JNICALL Java_com_halo_decomp_HaloPort_nativeMove(JNIEnv *e,jclass c,jfloat x,jfloat y) {
    pthread_mutex_lock(&lock);
    move_x=isfinite(x)?fmaxf(-1,fminf(1,x)):0;
    move_y=isfinite(y)?fmaxf(-1,fminf(1,y)):0;
    pthread_mutex_unlock(&lock);
}
JNIEXPORT void JNICALL Java_com_halo_decomp_HaloPort_nativeLook(JNIEnv *e,jclass c,jfloat x,jfloat y) {
    pthread_mutex_lock(&lock);
    if(mode==2 && isfinite(x) && isfinite(y)) { look_x+=x;look_y+=y; }
    pthread_mutex_unlock(&lock);
}
/* a physical mouse connected (ControllerPresence, HaloPort): the game captures it while it plays
(sdl_platform.c) and drives its menus' pointer with it */
static int mouse_present;
JNIEXPORT void JNICALL Java_com_halo_decomp_HaloPort_nativeMouse(JNIEnv *e,jclass c,jboolean present) {
    pthread_mutex_lock(&lock); mouse_present=present!=0; pthread_mutex_unlock(&lock);
}
int host_settings_mouse(void) {
    pthread_mutex_lock(&lock); int present=mouse_present; pthread_mutex_unlock(&lock); return present;
}
JNIEXPORT jint JNICALL Java_com_halo_decomp_HaloPort_nativeMode(JNIEnv *e,jclass c) {
    pthread_mutex_lock(&lock); int result=host_bink_active()?0:mode; pthread_mutex_unlock(&lock);return result;
}
JNIEXPORT void JNICALL Java_com_halo_decomp_HaloPort_nativeVolumes(JNIEnv *e,jclass c,jint master,jint effects,jint music) {
    int v[3]={master,effects,music};pthread_mutex_lock(&lock);
    audio_profile[0]=audio_file[0]=0;
    for(int i=0;i<3;i++) default_volumes[i]=volumes[i]=fmaxf(0,fminf(100,v[i]))/100.f;
    pthread_mutex_unlock(&lock);
}
void host_touch_mode(int value) {
    int next_mode = value & HALO_ANDROID_TOUCH_MODE_MASK;
    int next_aiming = next_mode == 2 && (value & HALO_ANDROID_TOUCH_AIMING);
    int next_zoomed = next_aiming && (value & HALO_ANDROID_TOUCH_ZOOMED);
    pthread_mutex_lock(&lock);
    if(mode!=next_mode) {reset();mode=next_mode;}
    if(aiming!=next_aiming || zoomed!=next_zoomed) motion_yaw=motion_pitch=0;
    aiming=next_aiming; zoomed=next_zoomed; mode_updated=SDL_GetTicks();
    pthread_mutex_unlock(&lock);
}
/* Called with lock held. A loading/pause stall must never retain an old
   gameplay status or sensor delta that would jump the view on the next frame.
   "Zoomed only" (the menu's gyro mode, issue 11) also needs the weapon zoomed in. */
static int motion_allowed(void) {
    return motion_enabled && mode==2 && aiming && (!motion_zoom_only || zoomed) && !settings_open &&
        !host_bink_active() && SDL_GetTicks()-mode_updated<=200;
}
JNIEXPORT void JNICALL Java_com_halo_decomp_MotionAim_nativeEnabled(JNIEnv *e,jclass c,jboolean enabled) {
    pthread_mutex_lock(&lock);motion_enabled=enabled;motion_yaw=motion_pitch=0;pthread_mutex_unlock(&lock);
}
JNIEXPORT void JNICALL Java_com_halo_decomp_MotionAim_nativeZoomOnly(JNIEnv *e,jclass c,jboolean zoom_only) {
    pthread_mutex_lock(&lock);motion_zoom_only=zoom_only!=0;motion_yaw=motion_pitch=0;pthread_mutex_unlock(&lock);
}
JNIEXPORT jboolean JNICALL Java_com_halo_decomp_MotionAim_nativeAiming(JNIEnv *e,jclass c) {
    pthread_mutex_lock(&lock);int allowed=motion_allowed();pthread_mutex_unlock(&lock);
    return allowed ? JNI_TRUE : JNI_FALSE;
}
/* Small Logcat status snapshot: UI can verify registration -> accepted
   input -> game consumption without opening the file/GFX diagnostics. */
JNIEXPORT jlong JNICALL Java_com_halo_decomp_MotionAim_nativeState(JNIEnv *e,jclass c) {
    pthread_mutex_lock(&lock);
    uint32_t state=(motion_enabled?1u:0u)|(mode==2?2u:0u)|(aiming?4u:0u)|
        (settings_open?8u:0u)|(host_bink_active()?16u:0u)|
        (SDL_GetTicks()-mode_updated<=200?32u:0u)|(zoomed?64u:0u)|(motion_zoom_only?128u:0u);
    uint64_t result=((uint64_t)motion_consumed<<32)|state;
    pthread_mutex_unlock(&lock);return (jlong)result;
}
JNIEXPORT void JNICALL Java_com_halo_decomp_MotionAim_nativeDelta(JNIEnv *e,jclass c,jfloat yaw,jfloat pitch) {
    if(!isfinite(yaw)||!isfinite(pitch)||fabsf(yaw)>.15f||fabsf(pitch)>.15f)return;
    pthread_mutex_lock(&lock);
    if(motion_allowed()) {
        motion_yaw=fmaxf(-.2f,fminf(.2f,motion_yaw+yaw));
        motion_pitch=fmaxf(-.2f,fminf(.2f,motion_pitch+pitch));
        motion_updated=SDL_GetTicks();
    }
    pthread_mutex_unlock(&lock);
}
void host_motion_look(float *yaw,float *pitch) {
    pthread_mutex_lock(&lock);
    int fresh=motion_allowed() && SDL_GetTicks()-motion_updated<=100;
    *yaw=fresh?motion_yaw:0;*pitch=fresh?motion_pitch:0;
    if(*yaw!=0 || *pitch!=0)motion_consumed++;
    motion_yaw=motion_pitch=0;
    pthread_mutex_unlock(&lock);
}
void host_touch_read(unsigned int *buttons,float *x,float *y) {
    pthread_mutex_lock(&lock);unsigned int bits=held;
    unsigned long long now=SDL_GetTicks();
    for(int i=0;i<20;i++) if(now<until[i]) bits|=1u<<i;
    *buttons=bits;*x=move_x;*y=move_y;pthread_mutex_unlock(&lock);
}
void host_touch_look(float *x,float *y) {
    pthread_mutex_lock(&lock);*x=look_x;*y=look_y;look_x=look_y=0;pthread_mutex_unlock(&lock);
}
float host_audio_gain(int category) {
    pthread_mutex_lock(&lock);float value=volumes[0];
    if(category==1 || category==2) value*=volumes[category];
    pthread_mutex_unlock(&lock);return value;
}

/* Profile directory is stable across display-name changes. Store the full key
   as well as the filename hash, so a collision cannot load another profile. */
void host_audio_profile(const char *key) {
    char root[768], saved_key[512]; int a,b,c; uint64_t hash=UINT64_C(14695981039346656037);
    if(!key || !*key || strlen(key)>=sizeof(audio_profile)) return;
    pthread_mutex_lock(&lock);
    if(!strcmp(audio_profile,key)) {pthread_mutex_unlock(&lock);return;}
    snprintf(audio_profile,sizeof(audio_profile),"%s",key);
    for(const unsigned char *p=(const unsigned char *)key;*p;p++) {hash^=*p;hash*=UINT64_C(1099511628211);}
    host_android_path(1,root,sizeof(root));
    size_t len=strlen(root);snprintf(root+len,sizeof(root)-len,"/android-volumes");
    mkdir(root,0770);
    snprintf(audio_file,sizeof(audio_file),"%s/%016llx.cfg",root,(unsigned long long)hash);
    for(int i=0;i<3;i++) volumes[i]=roundf(default_volumes[i]*10.f)/10.f;
    FILE *f=fopen(audio_file,"r");
    if(f) {
        if(fgets(saved_key,sizeof(saved_key),f)) {
            saved_key[strcspn(saved_key,"\r\n")]=0;
            if(!strcmp(saved_key,key) && fscanf(f,"%d %d %d",&a,&b,&c)==3 &&
                a>=0&&a<=10&&b>=0&&b<=10&&c>=0&&c<=10) {
                volumes[0]=a/10.f;volumes[1]=b/10.f;volumes[2]=c/10.f;
            }
        }
        fclose(f);
    }
    pthread_mutex_unlock(&lock);
}
int host_audio_level(int category) {
    if(category<0||category>2)return 10;
    pthread_mutex_lock(&lock);int v=(int)lroundf(volumes[category]*10.f);pthread_mutex_unlock(&lock);return v;
}
int host_audio_set_level(int category,int value) {
    char temporary[1060];int ok=0;
    if(category<0||category>2||value<0||value>10)return 0;
    pthread_mutex_lock(&lock);
    if(!audio_file[0]) {pthread_mutex_unlock(&lock);return 0;}
    float previous=volumes[category];volumes[category]=value/10.f;
    snprintf(temporary,sizeof(temporary),"%s.tmp",audio_file);
    FILE *f=fopen(temporary,"w");
    if(f) {
        ok=fprintf(f,"%s\n%d %d %d\n",audio_profile,(int)lroundf(volumes[0]*10),
            (int)lroundf(volumes[1]*10),(int)lroundf(volumes[2]*10))>0;
        if(fflush(f)!=0)ok=0;
        if(fsync(fileno(f))!=0)ok=0;
        if(fclose(f)!=0)ok=0;
        if(ok)ok=rename(temporary,audio_file)==0;
        if(!ok)unlink(temporary);
    }
    if(!ok)volumes[category]=previous;
    pthread_mutex_unlock(&lock);return ok;
}

/* UI thread writes, render/input threads read; never enter guest code from JNI. */
static float settings_brightness=0.0f, settings_gamma=1.0f;
static float settings_left_stick=1.0f, settings_right_stick=1.0f;
static unsigned int settings_stick_look_mask=HALO_ANDROID_RIGHT_STICK_LOOK;
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeOpen(JNIEnv *e,jclass c,jboolean open) {
    pthread_mutex_lock(&lock); settings_open=open; reset(); pthread_mutex_unlock(&lock);
}
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeDisplay(JNIEnv *e,jclass c,jint brightness,jint gamma) {
    pthread_mutex_lock(&lock);
    settings_brightness=(fmaxf(50,fminf(150,brightness))-100.f)/100.f;
    settings_gamma=fmaxf(50,fminf(200,gamma))/100.f;
    pthread_mutex_unlock(&lock);
}
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeSticks(JNIEnv *e,jclass c,jint left,jint right) {
    pthread_mutex_lock(&lock);
    settings_left_stick=fmaxf(50,fminf(150,left))/100.f;
    settings_right_stick=fmaxf(50,fminf(150,right))/100.f;
    pthread_mutex_unlock(&lock);
}
/* the settings' 60 FPS switch; the game asks once a frame (sdl_platform.c) */
static int settings_sixty_fps;
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeFrameRate(JNIEnv *e,jclass c,jboolean sixty) {
    pthread_mutex_lock(&lock); settings_sixty_fps=sixty!=0; pthread_mutex_unlock(&lock);
}
int host_settings_sixty_fps(void) {
    pthread_mutex_lock(&lock); int sixty=settings_sixty_fps; pthread_mutex_unlock(&lock); return sixty;
}
void host_settings_sticks(float *left,float *right) {
    pthread_mutex_lock(&lock);*left=settings_left_stick;*right=settings_right_stick;pthread_mutex_unlock(&lock);
}
/* Publish the applied Halo profile, even in menus/overlays where axes are blocked. */
void host_settings_stick_look_mask(unsigned int mask) {
    pthread_mutex_lock(&lock);
    settings_stick_look_mask=mask&(HALO_ANDROID_LEFT_STICK_LOOK|HALO_ANDROID_RIGHT_STICK_LOOK);
    pthread_mutex_unlock(&lock);
}
JNIEXPORT jint JNICALL Java_com_halo_decomp_SettingsOverlay_nativeLookSticks(JNIEnv *e,jclass c) {
    pthread_mutex_lock(&lock);unsigned int mask=settings_stick_look_mask;pthread_mutex_unlock(&lock);return (jint)mask;
}
int host_settings_active(void) {
    pthread_mutex_lock(&lock); int open=settings_open; pthread_mutex_unlock(&lock); return open;
}
void host_settings_display(float *brightness,float *gamma) {
    pthread_mutex_lock(&lock); *brightness=settings_brightness; *gamma=settings_gamma; pthread_mutex_unlock(&lock);
}
/* the menu's texture filtering (SettingsOverlay.java): 1 off, 2, 4 or 8
texels; 0 until the menu said, the configuration's
(display.anisotropic_filtering). d3d8_gl.c asks once a frame. */
static int settings_texture_filter;
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeTextureFilter(JNIEnv *e,jclass c,jint level) {
    pthread_mutex_lock(&lock); settings_texture_filter=level<1?1:level>16?16:level; pthread_mutex_unlock(&lock);
}
int host_settings_texture_filter(void) {
    pthread_mutex_lock(&lock); int level=settings_texture_filter; pthread_mutex_unlock(&lock); return level;
}
/* the menu's cheats: the switches (HALO_ANDROID_CHEAT_*) as the menu set
them, the buttons (HALO_ANDROID_CHEAT_ACTION_*) waiting for the game's next
frame (cheats.c android_cheats_update) and what each came to
(HALO_ANDROID_CHEAT_RESULT_*), for the menu to show */
static unsigned int settings_cheats, settings_cheat_actions;
static int settings_cheat_results[HALO_ANDROID_CHEAT_ACTIONS];
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeCheats(JNIEnv *e,jclass c,jint bits) {
    pthread_mutex_lock(&lock); settings_cheats=(unsigned int)bits&HALO_ANDROID_CHEAT_SWITCHES; pthread_mutex_unlock(&lock);
}
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeCheatAction(JNIEnv *e,jclass c,jint action) {
    if(action<0||action>=HALO_ANDROID_CHEAT_ACTIONS) return;
    pthread_mutex_lock(&lock);
    settings_cheat_actions|=1u<<action; settings_cheat_results[action]=HALO_ANDROID_CHEAT_RESULT_PENDING;
    pthread_mutex_unlock(&lock);
}
JNIEXPORT jint JNICALL Java_com_halo_decomp_SettingsOverlay_nativeCheatResult(JNIEnv *e,jclass c,jint action) {
    if(action<0||action>=HALO_ANDROID_CHEAT_ACTIONS) return HALO_ANDROID_CHEAT_RESULT_NO_GAME;
    pthread_mutex_lock(&lock); int result=settings_cheat_results[action]; pthread_mutex_unlock(&lock); return result;
}
unsigned int host_settings_cheats(unsigned int *actions) {
    pthread_mutex_lock(&lock);
    unsigned int bits=settings_cheats; *actions=settings_cheat_actions; settings_cheat_actions=0;
    pthread_mutex_unlock(&lock); return bits;
}
void host_settings_cheat_done(int action,int result) {
    if(action<0||action>=HALO_ANDROID_CHEAT_ACTIONS) return;
    pthread_mutex_lock(&lock); settings_cheat_results[action]=result; pthread_mutex_unlock(&lock);
}
/* the menu's "Unlock campaigns" (SettingsOverlay, General): the campaign's
list asks each time it is built (ui_widget_event_handler_functions.c) */
static int settings_campaign_unlocked;
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeCampaignUnlocked(JNIEnv *e,jclass c,jboolean on) {
    pthread_mutex_lock(&lock); settings_campaign_unlocked=on!=0; pthread_mutex_unlock(&lock);
}
int host_settings_campaign_unlocked(void) {
    pthread_mutex_lock(&lock); int on=settings_campaign_unlocked; pthread_mutex_unlock(&lock); return on;
}
/* the menu's anti-aliasing (0 off, 2 or 4 samples) and depth of field;
d3d8_gl.c asks once a frame and says once what the GPU allows (the menu
leaves the larger choices off): -1 not yet known, 0 none */
static int settings_msaa, settings_depth_of_field, settings_msaa_limit=-1;
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeMsaa(JNIEnv *e,jclass c,jint samples) {
    pthread_mutex_lock(&lock); settings_msaa=samples<2?0:samples>8?8:samples; pthread_mutex_unlock(&lock);
}
/* the depth of field: 0 off, 1 Dynamic (the autofocus), 2 Static (a fixed focus) */
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeDepthOfField(JNIEnv *e,jclass c,jint mode) {
    pthread_mutex_lock(&lock); settings_depth_of_field=mode==1||mode==2?mode:0; pthread_mutex_unlock(&lock);
}
int host_settings_depth_of_field_static(void) {
    pthread_mutex_lock(&lock); int fixed=settings_depth_of_field==2; pthread_mutex_unlock(&lock); return fixed;
}
JNIEXPORT jint JNICALL Java_com_halo_decomp_SettingsOverlay_nativeMsaaLimit(JNIEnv *e,jclass c) {
    pthread_mutex_lock(&lock); int limit=settings_msaa_limit; pthread_mutex_unlock(&lock); return limit;
}
int host_settings_msaa(void) {
    pthread_mutex_lock(&lock); int samples=settings_msaa; pthread_mutex_unlock(&lock); return samples;
}
/* the strength in per cent while it is on, 0 while off */
static int settings_depth_of_field_strength=50;
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeDepthOfFieldStrength(JNIEnv *e,jclass c,jint percent) {
    pthread_mutex_lock(&lock); settings_depth_of_field_strength=percent<10?10:percent>200?200:percent; pthread_mutex_unlock(&lock);
}
int host_settings_depth_of_field(void) {
    pthread_mutex_lock(&lock);
    int strength=settings_depth_of_field?settings_depth_of_field_strength:0;
    pthread_mutex_unlock(&lock); return strength;
}
void host_settings_msaa_limit(int samples) {
    pthread_mutex_lock(&lock); settings_msaa_limit=samples<0?0:samples; pthread_mutex_unlock(&lock);
}
/* the menu's FXAA (d3d8_gl.c xgpu_post_process asks once a frame) */
static int settings_fxaa;
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeFxaa(JNIEnv *e,jclass c,jboolean on) {
    pthread_mutex_lock(&lock); settings_fxaa=on!=0; pthread_mutex_unlock(&lock);
}
int host_settings_fxaa(void) {
    pthread_mutex_lock(&lock); int on=settings_fxaa; pthread_mutex_unlock(&lock); return on;
}
/* the menu's resolution (Display): the lines the game draws its picture in,
0 the screen's own (native); 1080 until the menu said, as its default.
d3d8_gl.c screen_mode_choose asks while it chooses the screen's mode, the
present (halo_screen_commit) once a frame. */
static int settings_resolution=1080;
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeResolution(JNIEnv *e,jclass c,jint lines) {
    lines=lines<=0?0:lines<480?480:lines>4320?4320:lines;
    pthread_mutex_lock(&lock); settings_resolution=lines; pthread_mutex_unlock(&lock);
}
int host_settings_resolution(void) {
    pthread_mutex_lock(&lock); int lines=settings_resolution; pthread_mutex_unlock(&lock); return lines;
}
/* the menu's upscaling (Display): 0 the plain linear stretch, 1 SGSR, 2 FSR
(host_upscale.c); host_settings_present asks once a frame */
static int settings_upscaler;
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeUpscaler(JNIEnv *e,jclass c,jint upscaler) {
    pthread_mutex_lock(&lock); settings_upscaler=upscaler<0||upscaler>2?0:upscaler; pthread_mutex_unlock(&lock);
}
int host_settings_upscaler(void) {
    pthread_mutex_lock(&lock); int upscaler=settings_upscaler; pthread_mutex_unlock(&lock); return upscaler;
}
/* the menu's mouse look (Controls, Keyboard & mouse): the sensitivity in per
cent of the configuration's and the Y axis upside down; 0 until the menu sent
them, then the configuration's values stand */
static int settings_mouse_set, settings_mouse_percent=100, settings_mouse_invert;
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeMouseLook(JNIEnv *e,jclass c,jint percent,jboolean invert) {
    percent=percent<1?1:percent>1000?1000:percent;
    pthread_mutex_lock(&lock);
    settings_mouse_set=1;settings_mouse_percent=percent;settings_mouse_invert=invert!=0;
    pthread_mutex_unlock(&lock);
}
int host_settings_mouse_look(float *sensitivity,int *invert) {
    pthread_mutex_lock(&lock);
    int set=settings_mouse_set;
    if(set){*sensitivity=settings_mouse_percent/100.0f;*invert=settings_mouse_invert;}
    pthread_mutex_unlock(&lock);
    return set;
}
/* the menu's FPS display (FpsCounter.java): the pictures shown and the frames
the game advanced in, counted since the start, and the size the pictures are
drawn at */
static unsigned int counted_pictures, counted_game_frames;
static int picture_width, picture_height;
void host_settings_picture(int width,int height) {
    pthread_mutex_lock(&lock); counted_pictures++; picture_width=width; picture_height=height; pthread_mutex_unlock(&lock);
}
void host_settings_game_frame(void) {
    pthread_mutex_lock(&lock); counted_game_frames++; pthread_mutex_unlock(&lock);
}
JNIEXPORT void JNICALL Java_com_halo_decomp_SettingsOverlay_nativeCounters(JNIEnv *e,jclass c,jintArray out) {
    jint values[4];
    if(!out || (*e)->GetArrayLength(e,out)<4) return;
    pthread_mutex_lock(&lock);
    values[0]=(jint)counted_pictures; values[1]=(jint)counted_game_frames;
    values[2]=picture_width; values[3]=picture_height;
    pthread_mutex_unlock(&lock);
    (*e)->SetIntArrayRegion(e,out,0,4,values);
}
