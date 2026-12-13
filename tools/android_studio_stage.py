#!/usr/bin/env python3
"""Stage a freshly built Android engine for the portable Studio project."""
import hashlib
import json
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build/android"
DEST = ROOT / "port/android/native"


def patch_automotive_surface(path):
    """Keep the AAOS aspect fix when regenerating staged SDL Java sources."""
    source = path.read_text(encoding="utf-8")
    marker = "// Halo AAOS: its render aspect must follow the inset-safe surface,"
    if marker in source:
        return
    anchor = "        synchronized(SDLActivity.getContext()) {"
    if source.count(anchor) != 1:
        raise SystemExit("SDL SDLSurface changed; review the AAOS surface-size patch before staging.")
    patch = "        // Halo AAOS: its render aspect must follow the inset-safe surface,\n        // not the physical display including the vehicle's system bars.\n        // This is sent before handleNativeState starts the game thread.\n        if (width > 0 && height > 0 && getContext().getPackageManager().hasSystemFeature(\n                android.content.pm.PackageManager.FEATURE_AUTOMOTIVE)) {\n            nDeviceWidth = width;\n            nDeviceHeight = height;\n        }\n\n"
    path.write_text(source.replace(anchor, patch + anchor, 1), encoding="utf-8")


def patch_async_rumble(path):
    """The game's thread hands rumble to a thread of its own (SDLControllerManager).

    The game refreshes the motors every frame while they run, and SDL calls
    hapticRumble on the game's thread, holding its joystick lock, for every
    change. A vibrator that answers slowly (an Anbernic RG477V on GammaOS,
    12.2026) dropped firefights to 15 frames a second; with vibration off
    they were smooth. Each device's newest request now waits for the thread,
    and the game's thread returns at once. Bytes, so that it keeps LF on
    Windows too."""
    source = path.read_bytes().decode("utf-8")
    marker = "// Halo: rumble on a thread of its own"
    if marker in source:
        return
    anchor = ("    static void hapticRumble(int device_id, float low_frequency_intensity, float high_frequency_intensity, int length) {\n"
              "        mHapticHandler.rumble(device_id, low_frequency_intensity, high_frequency_intensity, length);\n"
              "    }\n")
    stop_anchor = ("    static void hapticStop(int device_id)\n"
                   "    {\n"
                   "        mHapticHandler.stop(device_id);\n"
                   "    }\n")
    if source.count(anchor) != 1 or source.count(stop_anchor) != 1:
        raise SystemExit("SDL hapticRumble changed; review the rumble thread patch before staging.")
    patch = (
        "    " + marker + ": the game refreshes the motors every frame,\n"
        "    // and a vibrator that answers slowly (an Anbernic RG477V on GammaOS) held\n"
        "    // up the game's thread for each (15 frames a second in firefights). Each\n"
        "    // device's newest request waits here for the rumble thread.\n"
        "    private static final java.util.HashMap<Integer, float[]> sRumblePending = new java.util.HashMap<>();\n"
        "    private static android.os.Handler sRumbleHandler;\n"
        "\n"
        "    private static android.os.Handler rumbleHandler() {\n"
        "        synchronized (sRumblePending) {\n"
        "            if (sRumbleHandler == null) {\n"
        "                android.os.HandlerThread thread = new android.os.HandlerThread(\"SDLRumble\");\n"
        "                thread.start();\n"
        "                sRumbleHandler = new android.os.Handler(thread.getLooper());\n"
        "            }\n"
        "            return sRumbleHandler;\n"
        "        }\n"
        "    }\n"
        "\n"
        "    static void hapticRumble(int device_id, float low_frequency_intensity, float high_frequency_intensity, int length) {\n"
        "        final int device = device_id;\n"
        "        synchronized (sRumblePending) {\n"
        "            boolean waiting = sRumblePending.containsKey(device);\n"
        "            sRumblePending.put(device, new float[] { low_frequency_intensity, high_frequency_intensity, length });\n"
        "            if (waiting) {\n"
        "                return;\n"
        "            }\n"
        "        }\n"
        "        rumbleHandler().post(new Runnable() {\n"
        "            @Override\n"
        "            public void run() {\n"
        "                float[] request;\n"
        "                synchronized (sRumblePending) {\n"
        "                    request = sRumblePending.remove(device);\n"
        "                }\n"
        "                if (request == null) {\n"
        "                    return;\n"
        "                }\n"
        "                try {\n"
        "                    mHapticHandler.rumble(device, request[0], request[1], (int) request[2]);\n"
        "                } catch (Exception e) {\n"
        "                    Log.w(TAG, \"rumble failed: \" + e);\n"
        "                }\n"
        "            }\n"
        "        });\n"
        "    }\n")
    stop_patch = (
        "    static void hapticStop(int device_id)\n"
        "    {\n"
        "        final int device = device_id;\n"
        "        synchronized (sRumblePending) {\n"
        "            sRumblePending.remove(device);\n"
        "        }\n"
        "        rumbleHandler().post(new Runnable() {\n"
        "            @Override\n"
        "            public void run() {\n"
        "                try {\n"
        "                    mHapticHandler.stop(device);\n"
        "                } catch (Exception e) {\n"
        "                    Log.w(TAG, \"rumble stop failed: \" + e);\n"
        "                }\n"
        "            }\n"
        "        });\n"
        "    }\n")
    source = source.replace(anchor, patch, 1).replace(stop_anchor, stop_patch, 1)
    path.write_bytes(source.encode("utf-8"))


def patch_builtin_rumble(path):
    """A built-in controller without a motor of its own rumbles the device's.

    Handhelds such as a Retroid Pocket list their controller without a
    vibrator, so SDL never rumbled them even with a motor in the case. Needs
    patch_async_rumble first: the device's vibrator is driven from the rumble
    thread, and a request repeating the same strength is sent at most every
    half of its length. External controllers keep SDL's own behaviour."""
    source = path.read_bytes().decode("utf-8")
    marker = "// Halo: built-in controllers without a motor of their own"
    if marker in source:
        return
    call = "                    mHapticHandler.rumble(device, request[0], request[1], (int) request[2]);\n"
    anchor = "    static void hapticRumble(int device_id, float low_frequency_intensity, float high_frequency_intensity, int length) {\n"
    register = ("                    mJoysticks.add(joystick);\n"
                "                    SDLControllerManager.nativeAddJoystick(")
    if source.count(call) != 1 or source.count(anchor) != 1 or source.count(register) != 1:
        raise SystemExit("SDL rumble code changed; review the built-in rumble patch before staging.")
    helper = (
        "    " + marker + " rumble the\n"
        "    // device's (handhelds list their controller without a vibrator).\n"
        "    private static final java.util.HashMap<Integer, long[]> sDeviceRumbleLast = new java.util.HashMap<>();\n"
        "\n"
        "    static boolean deviceRumbleFallback(InputDevice device) {\n"
        "        if (device == null) {\n"
        "            return false;\n"
        "        }\n"
        "        if (Build.VERSION.SDK_INT < 29 /* Android 10 (Q) */) {\n"
        "            return false;\n"
        "        }\n"
        "        if (device.isExternal() || device.isVirtual()) {\n"
        "            return false;\n"
        "        }\n"
        "        if (Build.VERSION.SDK_INT >= 31 /* Android 12.0 (S) */) {\n"
        "            if (device.getVibratorManager().getVibratorIds().length > 0) {\n"
        "                return false;\n"
        "            }\n"
        "        }\n"
        "        Vibrator vibrator = (Vibrator) SDL.getContext().getSystemService(Context.VIBRATOR_SERVICE);\n"
        "        return vibrator != null && vibrator.hasVibrator();\n"
        "    }\n"
        "\n"
        "    // On the rumble thread only.\n"
        "    private static void rumbleDevice(int device_id, float low_frequency_intensity, float high_frequency_intensity, int length) {\n"
        "        if (!deviceRumbleFallback(InputDevice.getDevice(device_id))) {\n"
        "            mHapticHandler.rumble(device_id, low_frequency_intensity, high_frequency_intensity, length);\n"
        "            return;\n"
        "        }\n"
        "        Vibrator vibrator = (Vibrator) SDL.getContext().getSystemService(Context.VIBRATOR_SERVICE);\n"
        "        int value = Math.min(255, Math.round(((low_frequency_intensity * 0.6f) + (high_frequency_intensity * 0.4f)) * 255));\n"
        "        long now = android.os.SystemClock.uptimeMillis();\n"
        "        long[] last = sDeviceRumbleLast.get(device_id);\n"
        "        if (value < 1) {\n"
        "            if (last != null && last[0] != 0) {\n"
        "                vibrator.cancel();\n"
        "            }\n"
        "            sDeviceRumbleLast.put(device_id, new long[] { 0, now });\n"
        "            return;\n"
        "        }\n"
        "        if (last != null && last[0] == value && now - last[1] < length / 2) {\n"
        "            return;\n"
        "        }\n"
        "        int amplitude = vibrator.hasAmplitudeControl() ? value : VibrationEffect.DEFAULT_AMPLITUDE;\n"
        "        vibrator.vibrate(VibrationEffect.createOneShot(Math.max(length, 1), amplitude));\n"
        "        sDeviceRumbleLast.put(device_id, new long[] { value, now });\n"
        "    }\n"
        "\n")
    reg_patch = (
        "                    // Halo: a built-in controller without a motor of its own rumbles the device's.\n"
        "                    if (!can_rumble && SDLControllerManager.deviceRumbleFallback(joystickDevice)) {\n"
        "                        can_rumble = true;\n"
        "                        Log.i(\"SDLControllerManager\", \"Joystick \" + joystick.name + \" rumbles the device's vibrator\");\n"
        "                    }\n")
    source = source.replace(call, call.replace("mHapticHandler.rumble(", "rumbleDevice("), 1)
    source = source.replace(anchor, helper + anchor, 1)
    source = source.replace(register, reg_patch + register, 1)
    path.write_bytes(source.encode("utf-8"))


def main():
    files = ["assets/halo_guest.elf", "jniLibs/arm64-v8a/libmain.so",
             "jniLibs/arm64-v8a/libSDL3.so"]
    files += [f"assets/halo_guest_{address}.elf" for address in ("20000000", "60000000", "a0000000")]
    java = BUILD / "third_party/SDL3/android-project/app/src/main/java"
    for name in files:
        if not (BUILD / name).is_file():
            raise SystemExit(f"Missing {BUILD / name}; run ninja android first.")
    if not (java / "org/libsdl/app/SDLActivity.java").is_file():
        raise SystemExit("SDL Java sources are missing; run configure.py first.")
    for name in files:
        target = DEST / name
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(BUILD / name, target)
    target = DEST / "sdl-java"
    if target.exists():
        shutil.rmtree(target)
    shutil.copytree(java, target)
    patch_automotive_surface(target / "org/libsdl/app/SDLSurface.java")
    patch_async_rumble(target / "org/libsdl/app/SDLControllerManager.java")
    patch_builtin_rumble(target / "org/libsdl/app/SDLControllerManager.java")
    shutil.copy2(BUILD / "third_party/SDL3/LICENSE.txt", DEST / "SDL-LICENSE.txt")
    shutil.copy2(BUILD / "third_party/musl-1.2.5/COPYRIGHT", DEST / "MUSL-COPYRIGHT.txt")
    hashes = {str(p.relative_to(DEST)): hashlib.sha256(p.read_bytes()).hexdigest()
              for p in sorted(DEST.rglob("*")) if p.is_file() and p.name != "SHA256.json"}
    (DEST / "SHA256.json").write_text(json.dumps(hashes, indent=2) + "\n", encoding="utf-8")
    print(f"Staged {len(hashes)} files in {DEST}")


if __name__ == "__main__":
    main()
