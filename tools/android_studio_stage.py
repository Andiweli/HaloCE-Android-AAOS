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
    shutil.copy2(BUILD / "third_party/SDL3/LICENSE.txt", DEST / "SDL-LICENSE.txt")
    shutil.copy2(BUILD / "third_party/musl-1.2.5/COPYRIGHT", DEST / "MUSL-COPYRIGHT.txt")
    hashes = {str(p.relative_to(DEST)): hashlib.sha256(p.read_bytes()).hexdigest()
              for p in sorted(DEST.rglob("*")) if p.is_file() and p.name != "SHA256.json"}
    (DEST / "SHA256.json").write_text(json.dumps(hashes, indent=2) + "\n", encoding="utf-8")
    print(f"Staged {len(hashes)} files in {DEST}")


if __name__ == "__main__":
    main()
