"""Run the actual touch adapter and SELECT hold logic with a deterministic clock.

Uses the bundled RetroTouch control/layout classes. Android widgets, controller
presence, sensor-free activity shell and JNI sinks are fixtures. Requires a JDK.
"""
from pathlib import Path
import os
import subprocess
import tempfile
import zipfile

root = Path(__file__).resolve().parents[1]
java_root = root / "port/android/app/src/main/java/com/halo/decomp"
activity = (java_root / "HaloActivity.java").read_text()
port = (java_root / "HaloPort.java").read_text()
style = (java_root / "HaloTouchStyle.java").read_text()
jdk = Path(os.environ["JAVA_HOME"])

def block(source, marker):
    start = source.index(marker)
    brace = source.index("{", start)
    depth = 1
    end = brace + 1
    while depth:
        if source[end] == "{": depth += 1
        elif source[end] == "}": depth -= 1
        end += 1
    return source[start:end]

fields = activity[activity.index("    private final android.os.Handler settingsHandler"):
                  activity.index("    void releaseGameKeys()")]
methods = "\n".join(block(activity, marker) for marker in (
    "    private void cancelSelect()", "    private void beginSelect(",
    "    private void endSelect(", "    private void openMenu(", "    void touchSelect(", "    void cancelTouchSelect()"))
dispatch = block(activity, "        boolean gamepadBack =")
shell = '''package com.halo.decomp;
public class HaloActivity extends android.content.Context {
    final android.view.Window window=new android.view.Window();
    final SettingsOverlay settings=new SettingsOverlay(this);
    HaloPort port;boolean movie;
    android.view.Window getWindow(){return window;}
    boolean nativeMovieSkip(){return movie;}
    void cancelAll(){cancelSelect();}
    boolean held(){return selectHeld;}
''' + fields + methods + '''
    boolean physical(android.view.KeyEvent event){
        int key=event.getKeyCode();boolean down=event.getAction()==0;
''' + dispatch + '''
        return false;
    }
}
class SettingsOverlay {
    final HaloActivity activity;boolean open;int opens;
    SettingsOverlay(HaloActivity activity){this.activity=activity;}
    boolean isOpen(){return open;}
    void show(boolean controller){if(open)return;open=true;opens++;activity.port.overlay(true);}
    void close(){open=false;activity.port.overlay(false);}
}
'''
replacements = {
    "static native void nativeAction(int action, boolean down);":
        'static void nativeAction(int action,boolean down){actions.add(action+":"+down);}',
    "static native void nativeMove(float x, float y);": "static void nativeMove(float x,float y){}",
    "static native void nativeLook(float x, float y);": "static void nativeLook(float x,float y){}",
    "static native void nativeReset();": "static void nativeReset(){}",
    "static native int nativeMode();": "static int nativeMode(){return engineMode;}",
    "static native void nativeMouse(boolean present);":
        "static void nativeMouse(boolean present){mice.add(present);}",
    "static native void nativeVolumes(int master, int effects, int music);":
        "static void nativeVolumes(int master,int effects,int music){}",
}
for old, new in replacements.items():
    assert port.count(old) == 1
    port = port.replace(old, new)
port = port.replace("final class HaloPort {", """final class HaloPort {
    static int engineMode=2;
    static final java.util.List<String> actions=new java.util.ArrayList<>();
    static final java.util.List<Boolean> mice=new java.util.ArrayList<>();""")

stubs = {
    "org/json/JSONException": '''public class JSONException extends Exception {
        public JSONException(String message){super(message);}
    }''',
    "org/json/JSONObject": '''public class JSONObject {}''',
    "org/json/JSONArray": '''public class JSONArray {}''',
    "android/content/SharedPreferences": '''public interface SharedPreferences {
        int getInt(String key,int fallback);
    }''',
    "android/content/Context": '''public class Context {
        public SharedPreferences getSharedPreferences(String name,int mode){return (key,value)->value;}
    }''',
    "android/util/Log": '''public class Log {
        public static int i(String tag,String text){return 0;}
    }''',
    "android/os/Looper": '''public class Looper {
        public static Looper getMainLooper(){return new Looper();}
    }''',
    "android/os/Handler": '''public class Handler {
        private static long now;
        private static final java.util.List<Task> tasks=new java.util.ArrayList<>();
        static class Task {Handler handler;Runnable callback;long at;
            Task(Handler h,Runnable r,long at){handler=h;callback=r;this.at=at;}}
        public Handler(Looper looper){}
        public boolean post(Runnable callback){return postDelayed(callback,0);}
        public boolean postDelayed(Runnable callback,long delay){tasks.add(new Task(this,callback,now+delay));return true;}
        public void removeCallbacks(Runnable callback){tasks.removeIf(t->t.handler==this && t.callback==callback);}
        public static void advance(long duration){
            long end=now+duration;
            while(true){
                Task next=null;
                for(Task t:tasks)if(t.at<=end && (next==null || t.at<next.at))next=t;
                if(next==null)break;
                tasks.remove(next);now=next.at;next.callback.run();
            }
            now=end;
        }
    }''',
    "android/view/View": '''public class View {
        public static final int GONE=8,VISIBLE=0;
        public boolean focused=true;public int visibility;
        public interface OnTouchListener {boolean onTouch(View view,MotionEvent event);}
        protected OnTouchListener touchListener;
        public void setOnTouchListener(OnTouchListener listener){touchListener=listener;}
        public void setVisibility(int visibility){this.visibility=visibility;}
        public boolean hasWindowFocus(){return focused;}
        public boolean dispatchTouchEvent(MotionEvent event){return touchListener.onTouch(this,event);}
    }''',
    "android/view/ViewGroup": '''public class ViewGroup extends View {
        public static class LayoutParams {public LayoutParams(int width,int height){}}
        public void addView(View view,LayoutParams params){}
    }''',
    "android/view/Window": '''public class Window {
        public final View decor=new View();public View getDecorView(){return decor;}
    }''',
    "android/view/MotionEvent": '''public class MotionEvent {
        public static final int ACTION_UP=1,ACTION_CANCEL=3,ACTION_POINTER_UP=6;
        private final int action;public MotionEvent(int action){this.action=action;}
        public int getActionMasked(){return action;}
    }''',
    "android/view/InputDevice": '''public class InputDevice {
        public static final int SOURCE_GAMEPAD=0x401;
        public static boolean present=true;
        public static InputDevice getDevice(int id){return present && id==1?new InputDevice():null;}
    }''',
    "android/view/KeyEvent": '''public class KeyEvent {
        public static final int ACTION_DOWN=0,KEYCODE_BACK=4,KEYCODE_BUTTON_SELECT=109,KEYCODE_F1=131;
        private final int action,key,source;private final boolean canceled;private final int repeat;
        public KeyEvent(int action,boolean canceled,int repeat){this(KEYCODE_BUTTON_SELECT,0x401,action,canceled,repeat);}
        public KeyEvent(int key,int source,int action,boolean canceled,int repeat){
            this.key=key;this.source=source;this.action=action;this.canceled=canceled;this.repeat=repeat;}
        public boolean isFromSource(int s){return (source&s)==s;}
        public int getKeyCode(){return key;}public int getAction(){return action;}
        public int getRepeatCount(){return repeat;}public int getDeviceId(){return 1;}
        public boolean isCanceled(){return canceled;}
    }''',
    "com/halo/decomp/ControllerPresence": '''public class ControllerPresence {
        public static final int CONTROLLER=1,KEYBOARD=2,MOUSE=4,POINTER=8,HIDING=7;
        public static boolean connected;public static int keyboardMouse;
        public static boolean isControllerConnected(android.content.Context context){return connected;}
        public static int inputs(android.content.Context context){return (connected?CONTROLLER:0)|keyboardMouse;}
    }''',
    # RetroTouch's icons build their paths when the class loads (1.0.0-beta.13)
    "android/graphics/Path": '''public class Path {
        public void moveTo(float x,float y){} public void lineTo(float x,float y){}
        public void cubicTo(float a,float b,float c,float d,float e,float f){} public void close(){}
        public void computeBounds(RectF bounds,boolean exact){}
    }''',
    "android/graphics/RectF": "public class RectF {}",
    "com/ast/retrotouch/RetroTouchView": '''public class RetroTouchView extends android.view.View {
        public static RetroTouchView last;
        public final java.util.Map<String,String> actions=new java.util.LinkedHashMap<>();
        public RetroTouchLayout gameplay,navigation;private RetroTouchListener listener;
        private RetroTouchMode mode=RetroTouchMode.OFF;private boolean editing,selectPressed;
        public RetroTouchView(android.content.Context context){last=this;}
        public void registerAction(String id,String label){actions.put(id,label);}
        public final java.util.Map<String,RetroTouchIcon> icons=new java.util.HashMap<>();
        public void registerAction(String id,String label,RetroTouchColors colors,RetroTouchIcon icon){
            actions.put(id,label);if(icon!=null)icons.put(id,icon);}
        public final java.util.List<RetroTouchButtonStyle> styles=new java.util.ArrayList<>();
        public void setAvailableButtonStyles(RetroTouchButtonStyle... styles){
            this.styles.clear();this.styles.addAll(java.util.Arrays.asList(styles));}
        public void setDefaultButtonStyle(RetroTouchButtonStyle style){}
        public void setDefaultColors(RetroTouchColors colors){}
        public final java.util.List<RetroTouchSkin> skins=new java.util.ArrayList<>();
        public String skin;
        public void registerSkin(RetroTouchSkin skin){skins.add(skin);}
        public void setDefaultSkin(String id){}
        public void setSkin(String id){skin=id;}
        public final java.util.Map<String,RetroTouchButtonShape> shapes=new java.util.HashMap<>();
        public void setButtonShape(String id,RetroTouchButtonShape shape){shapes.put(id,shape);}
        public void setGameplayLayout(RetroTouchLayout layout){gameplay=layout;}
        public void setNavigationLayout(RetroTouchLayout layout){navigation=layout;}
        public void setLookWhileHoldingAction(String id,boolean enabled){}
        public void setAutoHideOnController(boolean enabled){}
        public void setListener(RetroTouchListener listener){this.listener=listener;}
        public void setMode(RetroTouchMode mode){if(this.mode!=mode)releaseAllInputs();this.mode=mode;}
        public RetroTouchMode getMode(){return mode;}
        public boolean isEditing(){return editing;}
        public void setEditing(boolean editing){
            releaseAllInputs();this.editing=editing;listener.onEditorStateChanged(editing);
        }
        public void press(String id,boolean down){
            if(id.equals("select"))selectPressed=down;listener.onAction(id,down);
        }
        public void releaseAllInputs(){if(selectPressed){selectPressed=false;listener.onAction("select",false);}}
        public boolean onTouchEvent(android.view.MotionEvent event){
            if(event.getActionMasked()==3)releaseAllInputs();
            if(event.getActionMasked()==1 && selectPressed)press("select",false);
            return true;
        }
    }''',
}
checks = r'''
package com.halo.decomp;
import android.os.Handler;
import android.view.*;
import com.ast.retrotouch.*;
class TouchSelectTest {
    static void check(boolean ok,String message){if(!ok)throw new AssertionError(message);}
    // a finger on SELECT; it lets go through the touch listener, as a real lift does
    static void press(RetroTouchView view,boolean down){
        if(down)view.press("select",true);else view.dispatchTouchEvent(new MotionEvent(MotionEvent.ACTION_UP));
    }
    static boolean containsSelect(RetroTouchLayout layout){
        return layout.getControls().stream().anyMatch(c->"select".equals(c.getActionId()));
    }
    static KeyEvent key(boolean down,boolean canceled,int repeat){return new KeyEvent(down?0:1,canceled,repeat);}
    /* Back of a gamepad (the Shield controller), or of the phone's navigation (keyboard source) */
    static KeyEvent back(boolean down,boolean gamepad,int repeat){
        return new KeyEvent(KeyEvent.KEYCODE_BACK,gamepad?InputDevice.SOURCE_GAMEPAD:0x101,down?0:1,false,repeat);}
    public static void main(String[] args){
        HaloActivity a=new HaloActivity();HaloPort p=new HaloPort(a,new ViewGroup());a.port=p;
        RetroTouchView v=RetroTouchView.last;
        check(v.actions.containsKey("select"),"editor SELECT registration");
        // one skin, the ICONS style only (nothing to switch), the RE-like shapes in it
        check(v.styles.equals(java.util.List.of(RetroTouchButtonStyle.ICONS)),"only the ICONS style");
        check(v.skins.size()==1 && "halo".equals(v.skin),"one skin, chosen");
        RetroTouchSkin skin=v.skins.get(0);
        for(String id:new String[]{"fire","grenade","flashlight","grenade_type"})
            check(skin.getLook(id).getShape()==RetroTouchButtonShape.ROUNDED_RECT &&
                skin.getLook(id).getAspect()==HaloTouchStyle.SHOULDER_ASPECT,id+" a wide rounded rectangle");
        for(String id:new String[]{"pause","select"})
            check(skin.getLook(id).getShape()==RetroTouchButtonShape.ROUNDED_RECT &&
                skin.getLook(id).getAspect()==HaloTouchStyle.START_ASPECT,id+" a rectangle");
        check(skin.getLook("jump")==null,"face buttons round");
        for(String id:new String[]{"fire","jump","crouch","use","melee","weapon","grenade","grenade_type",
                "flashlight","zoom","pause","select"})
            check(v.icons.containsKey(id),id+" has a symbol");
        for(String id:new String[]{"menu_ok","menu_back","menu_x","menu_y"})
            check(v.actions.containsKey(id) && !v.icons.containsKey(id),id+" keeps its word");
        check(containsSelect(v.gameplay) && containsSelect(v.navigation),"both default layouts have SELECT");
        check(v.gameplay.getGameId().equals("halo_ce_gameplay_v1") &&
            v.navigation.getGameId().equals("halo_ce_navigation_v2"),"gameplay layout kept, menus' layout new");
        press(v,true);press(v,false);Handler.advance(600);check(a.settings.opens==0,"inactive adapter blocks SELECT");
        p.resume();Handler.advance(0);HaloPort.actions.clear();
        // a tap of SELECT opens the in-game menu when it is let go (28.11.2026, as CubeEvil4's)
        press(v,true);Handler.advance(100);check(a.settings.opens==0,"nothing while it is held");
        press(v,false);check(a.settings.opens==1 && a.settings.open,"a touch tap opens the menu without a controller");
        check(v.visibility==View.GONE,"overlay hides touch controls");
        check(HaloPort.actions.isEmpty(),"a tap injects no Back");
        a.settings.close();Handler.advance(100);
        // held half a second: Halo's Back for as long as it is held, no menu
        press(v,true);Handler.advance(499);check(HaloPort.actions.isEmpty(),"499 ms: nothing yet");
        Handler.advance(1);check(HaloPort.actions.equals(java.util.List.of("9:true")),"500 ms holds Halo's Back");
        press(v,false);check(a.settings.opens==1 && HaloPort.actions.equals(java.util.List.of("9:true","9:false")),
            "its release lets Back go and opens nothing");
        HaloPort.actions.clear();
        press(v,true);Handler.advance(100);v.dispatchTouchEvent(new MotionEvent(MotionEvent.ACTION_CANCEL));
        Handler.advance(600);check(a.settings.opens==1 && HaloPort.actions.isEmpty(),"canceled touch: neither menu nor Back");
        press(v,true);Handler.advance(600);p.focusLost();
        check(HaloPort.actions.equals(java.util.List.of("9:true","9:false")),"focus loss lets a held Back go");
        HaloPort.actions.clear();press(v,false);check(a.settings.opens==1 && HaloPort.actions.isEmpty(),"and its release does nothing");
        a.window.decor.focused=false;press(v,true);press(v,false);Handler.advance(600);
        check(a.settings.opens==1,"unfocused window: no menu");a.window.decor.focused=true;
        press(v,true);p.suspend();press(v,false);Handler.advance(600);check(a.settings.opens==1,"suspend cancels the press");
        p.resume();Handler.advance(0);
        press(v,true);v.setEditing(true);press(v,false);Handler.advance(600);check(a.settings.opens==1,"the editor cancels the press");
        press(v,true);press(v,false);check(a.settings.opens==1,"editing cannot open settings");
        v.setEditing(false);HaloPort.actions.clear();
        press(v,true);ControllerPresence.connected=true;Handler.advance(600);press(v,false);
        check(a.settings.opens==1 && v.visibility==View.GONE && HaloPort.actions.isEmpty(),"controller connection cancels the touch press");
        press(v,true);press(v,false);check(a.settings.opens==1,"hidden touch control remains blocked");
        ControllerPresence.connected=false;Handler.advance(100);
        press(v,true);HaloPort.engineMode=1;Handler.advance(600);press(v,false);
        check(a.settings.opens==1 && v.getMode()==RetroTouchMode.NAVIGATION,"mode switch cancels a pending press");
        press(v,true);press(v,false);check(a.settings.opens==2,"navigation layout also opens overlay");
        a.settings.close();Handler.advance(100);HaloPort.actions.clear();

        v.press("nav_right",true);v.press("nav_right",false);
        check(HaloPort.actions.equals(java.util.Arrays.asList("15:true","15:false")),"existing native action indices preserved");
        // the menus' face buttons carry their words but do what Jump, Melee, Reload and Weapon do
        HaloPort.actions.clear();v.press("menu_ok",true);v.press("menu_ok",false);v.press("menu_back",true);
        v.press("menu_x",true);v.press("menu_y",true);
        check(HaloPort.actions.equals(java.util.Arrays.asList("0:true","0:false","1:true","2:true","3:true")),
            "menu buttons press the actions they stand for");
        v.press("menu_back",false);v.press("menu_x",false);v.press("menu_y",false);HaloPort.actions.clear();
        HaloPort.actions.clear();a.physical(key(true,false,0));Handler.advance(100);a.physical(key(false,false,0));
        check(a.settings.opens==3 && a.settings.open && HaloPort.actions.isEmpty(),"physical SELECT tap opens the menu");
        a.physical(key(true,false,0));a.physical(key(false,false,0));
        check(!a.settings.open && HaloPort.actions.isEmpty(),"SELECT again closes it");
        HaloPort.actions.clear();a.physical(key(true,false,0));a.physical(key(true,false,1));Handler.advance(500);
        check(HaloPort.actions.equals(java.util.List.of("9:true")),"physical SELECT held holds Halo's Back");
        a.physical(key(false,false,0));
        check(a.settings.opens==3 && HaloPort.actions.equals(java.util.List.of("9:true","9:false")),"its release lets Back go, no menu");
        HaloPort.actions.clear();
        a.physical(key(true,false,0));InputDevice.present=false;a.physical(key(false,false,0));
        check(a.settings.opens==3,"removed physical device cannot open overlay");
        InputDevice.present=true;
        a.physical(key(true,false,0));a.physical(key(false,true,0));check(a.settings.opens==3,"a canceled SELECT opens nothing");
        a.physical(key(true,false,0));a.cancelAll();a.physical(key(false,false,0));Handler.advance(600);
        check(a.settings.opens==3 && HaloPort.actions.isEmpty(),"activity lifecycle cancellation ends the press");
        a.movie=true;a.physical(key(true,false,0));a.physical(key(false,false,0));a.movie=false;
        check(a.settings.opens==3 && HaloPort.actions.isEmpty(),"a tap during a film skips it, no menu");
        press(v,true);a.physical(key(false,false,0));check(a.settings.opens==3,"other input source cannot release the touch press");
        press(v,false);check(a.settings.opens==4,"the touch release opens it");
        a.settings.close();Handler.advance(100);
        check(HaloPort.actions.isEmpty(),"no unintended gameplay actions after cancellation");
        // a gamepad's Back stands in for SELECT (the Shield controller has none)
        HaloPort.actions.clear();check(a.physical(back(true,true,0)),"gamepad Back taken");Handler.advance(100);
        check(a.physical(back(false,true,0)),"its release taken");
        check(a.settings.opens==5 && a.settings.open && HaloPort.actions.isEmpty(),"a gamepad Back tap opens the menu");
        check(!a.physical(back(true,true,0)),"a new gamepad Back reaches the open overlay (its Back)");
        a.settings.close();Handler.advance(100);
        HaloPort.actions.clear();a.physical(back(true,true,0));a.physical(back(true,true,1));Handler.advance(500);
        check(HaloPort.actions.equals(java.util.List.of("9:true")),"a long gamepad Back holds Halo's Back");
        check(a.physical(back(false,true,0)) && HaloPort.actions.equals(java.util.List.of("9:true","9:false")) && !a.held() &&
            a.settings.opens==5,"its release lets it go and ends the hold");
        HaloPort.actions.clear();
        check(!a.physical(back(true,false,0)) && !a.physical(back(false,false,0)) && !a.held(),
            "the phone's Back (no gamepad) is left alone");
        Handler.advance(600);check(a.settings.opens==5 && HaloPort.actions.isEmpty(),"and opens nothing");
        // a keyboard's F1 is SELECT: a tap the in-game menu, held Halo's Back
        HaloPort.actions.clear();a.physical(new KeyEvent(KeyEvent.KEYCODE_F1,0x101,0,false,0));Handler.advance(100);a.physical(new KeyEvent(KeyEvent.KEYCODE_F1,0x101,1,false,0));
        check(a.settings.opens==6 && a.settings.open && HaloPort.actions.isEmpty(),"an F1 tap opens the in-game menu");
        a.physical(new KeyEvent(KeyEvent.KEYCODE_F1,0x101,0,false,0));a.physical(new KeyEvent(KeyEvent.KEYCODE_F1,0x101,1,false,0));check(!a.settings.open,"F1 again closes it");
        HaloPort.actions.clear();a.physical(new KeyEvent(KeyEvent.KEYCODE_F1,0x101,0,false,0));Handler.advance(500);
        check(HaloPort.actions.equals(java.util.List.of("9:true")),"F1 held holds Halo's Back");
        a.physical(new KeyEvent(KeyEvent.KEYCODE_F1,0x101,1,false,0));check(a.settings.opens==6 && HaloPort.actions.equals(java.util.List.of("9:true","9:false")),"its release lets Back go");
        HaloPort.actions.clear();
        // a keyboard or a mouse hides the touch controls; the mouse is told to the game
        HaloPort.mice.clear();ControllerPresence.keyboardMouse=ControllerPresence.KEYBOARD;Handler.advance(100);
        check(v.visibility==View.GONE && v.getMode()==RetroTouchMode.OFF,"a keyboard hides the touch controls");
        check(HaloPort.mice.isEmpty(),"a keyboard alone is no mouse");
        ControllerPresence.keyboardMouse=ControllerPresence.MOUSE|ControllerPresence.POINTER;Handler.advance(100);
        check(v.visibility==View.GONE && HaloPort.mice.equals(java.util.List.of(true)),"a mouse hides them and is told");
        // a finger on the screen brings them back while the mouse is still there, and the game keeps the mouse;
        // using it hides them again
        p.fingerUsed();
        check(v.visibility==View.VISIBLE && HaloPort.mice.equals(java.util.List.of(true)),"a finger: touch again, mouse kept");
        p.deskUsed(true);
        check(v.visibility==View.GONE && HaloPort.mice.equals(java.util.List.of(true)),"the mouse used: hidden");
        ControllerPresence.keyboardMouse=0;Handler.advance(100);
        check(v.visibility==View.VISIBLE && HaloPort.mice.equals(java.util.List.of(true,false)),
            "both gone: the touch controls again, no mouse");
        // a Chromebook's own touchpad (built in, 24.11.2026): the touch controls stay until it is used, but the game
        // has the mouse at once, also after a finger and with the touch controls suppressed
        HaloPort.mice.clear();ControllerPresence.keyboardMouse=ControllerPresence.POINTER;Handler.advance(100);
        check(v.visibility==View.VISIBLE && HaloPort.mice.equals(java.util.List.of(true)),"a built-in touchpad: the game has the mouse");
        p.deskUsed(true);check(v.visibility==View.GONE && HaloPort.mice.equals(java.util.List.of(true)),"the touchpad used: hidden");
        p.fingerUsed();check(v.visibility==View.VISIBLE && HaloPort.mice.equals(java.util.List.of(true)),"a finger keeps the mouse");
        p.touchControls(HaloPort.TOUCH_NEVER);check(v.visibility==View.GONE && HaloPort.mice.equals(java.util.List.of(true)),
            "suppressed: still the mouse");
        p.touchControls(HaloPort.TOUCH_AUTO);ControllerPresence.keyboardMouse=0;Handler.advance(100);
        check(HaloPort.mice.equals(java.util.List.of(true,false)),"the touchpad gone: no mouse");
        // a device that lists no mouse but sends a mouse's pointer: the game takes it, until a finger
        HaloPort.mice.clear();p.deskUsed(true);check(HaloPort.mice.equals(java.util.List.of(true)),"an unlisted mouse used: told");
        p.fingerUsed();Handler.advance(100);check(v.visibility==View.VISIBLE && HaloPort.mice.equals(java.util.List.of(true,false)),
            "a finger: no mouse again");
        // a built-in keyboard (a Galaxy A36's listed one, a Chromebook's): nothing hides until a key is used
        HaloPort.mice.clear();p.deskUsed(false);
        check(v.visibility==View.GONE && HaloPort.mice.isEmpty(),"a built-in keyboard's key hides the touch controls");
        p.fingerUsed();Handler.advance(100);
        check(v.visibility==View.VISIBLE,"and a finger brings them back");
        // Auto follows the input used last (23.11.2026): a finger shows them beside a controller, its use hides them
        ControllerPresence.connected=true;Handler.advance(100);check(v.visibility==View.GONE,"auto: a controller connected hides them");
        p.fingerUsed();Handler.advance(100);
        check(v.visibility==View.VISIBLE && v.getMode()!=RetroTouchMode.OFF,"auto: a finger shows them beside a controller");
        HaloPort.actions.clear();v.press("fire",true);v.press("fire",false);
        check(HaloPort.actions.equals(java.util.Arrays.asList("7:true","7:false")),"auto: and they play");
        p.controllerInput();Handler.advance(100);check(v.visibility==View.GONE,"auto: the controller used hides them");
        Handler.advance(500);check(v.visibility==View.GONE,"and they stay hidden while it is there");
        p.fingerUsed();Handler.advance(100);check(v.visibility==View.VISIBLE,"auto: a finger again shows them");
        ControllerPresence.connected=false;Handler.advance(100);check(v.visibility==View.VISIBLE,"the controller gone: shown");
        // the menu's choice (23.11.2026): Force shows them with a controller there, Suppress hides them with nothing there
        check(HaloPort.touchSetting(7)==HaloPort.TOUCH_AUTO && HaloPort.touchSetting(2)==HaloPort.TOUCH_NEVER,
            "a stored choice: one of the three, else Auto");
        ControllerPresence.connected=true;Handler.advance(100);check(v.visibility==View.GONE,"auto: a controller hides them");
        p.touchControls(HaloPort.TOUCH_ALWAYS);Handler.advance(100);
        check(v.visibility==View.VISIBLE && v.getMode()!=RetroTouchMode.OFF,"force: shown with a controller there");
        HaloPort.actions.clear();v.press("fire",true);v.press("fire",false);
        check(HaloPort.actions.equals(java.util.Arrays.asList("7:true","7:false")),"force: the buttons play");
        p.deskUsed(false);Handler.advance(100);check(v.visibility==View.VISIBLE,"force: a key leaves them shown");
        ControllerPresence.connected=false;p.fingerUsed();
        p.touchControls(HaloPort.TOUCH_NEVER);Handler.advance(100);
        check(v.visibility==View.GONE && v.getMode()==RetroTouchMode.OFF,"suppress: hidden with nothing connected");
        HaloPort.actions.clear();v.press("fire",true);v.press("fire",false);
        check(HaloPort.actions.isEmpty(),"suppress: the buttons do nothing");
        p.fingerUsed();Handler.advance(100);check(v.visibility==View.GONE,"suppress: a finger leaves them hidden");
        press(v,true);press(v,false);Handler.advance(600);check(a.settings.opens==6 && !a.settings.open,"suppress: no touch SELECT");
        p.touchControls(HaloPort.TOUCH_AUTO);Handler.advance(100);check(v.visibility==View.VISIBLE,"auto again: shown");
        p.suspend();
        System.out.println("Production SELECT adapter: a tap opens the menu, held 500 ms Halo's Back; both layouts/editor, reentrant release, cancel, focus, lifecycle, editor, controller, keyboard and mouse (connected or used, a finger brings touch back), the menu's Auto (the input used last)/Force/Suppress, mode, physical SELECT, F1 and gamepad Back passed.");
    }
}
'''
with tempfile.TemporaryDirectory(prefix="halo-select-") as directory:
    work = Path(directory)
    jar = work / "retrotouch.jar"
    with zipfile.ZipFile(root / "port/android/app/libs/retrotouch.aar") as archive:
        jar.write_bytes(archive.read("classes.jar"))
    sources = []
    for name, body in stubs.items():
        file = work / (name + ".java")
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text("package " + name.rsplit("/", 1)[0].replace("/", ".") + ";\n" + body)
        sources.append(str(file))
    for name, body in (("HaloActivity", shell), ("HaloPort", port), ("HaloTouchStyle", style), ("TouchSelectTest", checks)):
        file = work / "com/halo/decomp" / (name + ".java")
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(body)
        sources.append(str(file))
    subprocess.run([str(jdk / "bin/javac"), "-cp", str(jar), "-d", str(work), *sources], check=True)
    subprocess.run([str(jdk / "bin/java"), "-ea", "-cp", str(work) + os.pathsep + str(jar),
                    "com.halo.decomp.TouchSelectTest"], check=True)
