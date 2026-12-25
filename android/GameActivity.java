package com.eli.fnr3port;

import android.app.NativeActivity;
import android.hardware.input.InputManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.system.Os;
import android.util.Log;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.View;
import android.view.WindowManager;
import android.widget.Toast;
import java.io.File;

/** The game itself runs in libps2EntryRunner.so. This only hands over the player's file and the settings. */
public class GameActivity extends NativeActivity {
    private static boolean started; // the game can start once per process

    @Override protected void onCreate(Bundle state) {
        boolean ready = !started && prepare();
        if (ready) started = true;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 28) {
            WindowManager.LayoutParams p = getWindow().getAttributes();
            p.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(p);
        }
        if (!ready) { // NativeActivity would start the game in super.onCreate, so the process ends here instead
            Toast.makeText(getApplicationContext(), "Please start the app again.", Toast.LENGTH_LONG).show();
            System.exit(0);
        }
        super.onCreate(state);
        hideBars();
        try { // after super.onCreate: the game's library reads the settings above when it is loaded
            System.loadLibrary("ps2EntryRunner");
            android.os.HandlerThread t = new android.os.HandlerThread("rumble");
            t.start();
            shaker = new android.os.Handler(t.getLooper());
            InputManager inputs = (InputManager) getSystemService(INPUT_SERVICE);
            inputs.registerInputDeviceListener(new InputManager.InputDeviceListener() {
                @Override public void onInputDeviceAdded(int id) { lookForController(); }
                @Override public void onInputDeviceRemoved(int id) { lookForController(); }
                @Override public void onInputDeviceChanged(int id) { lookForController(); }
            }, null);
            lookForController();
        } catch (Throwable e) { Log.w("ps2x", "controllers", e); }
    }

    private static native void nativeController(boolean connected); // ps2_pad.cpp
    private boolean controller;

    // The game's vibration, for the controller only: the phone itself never shakes.
    private static volatile int padId = -1;
    private static android.os.Handler shaker;
    /** Called by the game (ps2_pad.cpp): the small motor is on or off, the large one 0 to 255. An order lasts a second at most. */
    static void rumble(final int small, final int large) {
        android.os.Handler h = shaker;
        if (h != null) h.post(new Runnable() { @Override public void run() {
            try { shake(small, large); } catch (Throwable e) { Log.w("ps2x", "vibration", e); }
        } });
    }
    private static void shake(int small, int large) {
        InputDevice d = InputDevice.getDevice(padId);
        if (d == null) return;
        if (Build.VERSION.SDK_INT >= 31) { TwoMotors.shake(d, small, large); return; }
        android.os.Vibrator v = d.getVibrator();
        if (!v.hasVibrator()) return;
        int power = Math.max(large, small != 0 ? 110 : 0);
        if (power == 0) v.cancel(); else v.vibrate(order(v, power));
    }
    static android.os.VibrationEffect order(android.os.Vibrator v, int power) {
        return android.os.VibrationEffect.createOneShot(1000, v.hasAmplitudeControl() ? Math.max(1, Math.min(255, power)) : android.os.VibrationEffect.DEFAULT_AMPLITUDE);
    }
    /** Android 12 and later know the motors of a controller one by one. */
    private static final class TwoMotors {
        static void shake(InputDevice d, int small, int large) {
            android.os.VibratorManager m = d.getVibratorManager();
            int[] ids = m.getVibratorIds();
            if (ids.length == 0) return;
            if (ids.length == 1) { large = Math.max(large, small != 0 ? 110 : 0); small = 0; }
            if (small == 0 && large == 0) { m.cancel(); return; }
            android.os.CombinedVibration.ParallelCombination both = android.os.CombinedVibration.startParallel();
            if (large != 0) both.addVibrator(ids[0], order(m.getVibrator(ids[0]), large));
            if (small != 0) both.addVibrator(ids[1], order(m.getVibrator(ids[1]), 180));
            m.vibrate(both.combine());
        }
        static int count(InputDevice d) { return d.getVibratorManager().getVibratorIds().length; }
    }

    /** With a controller, the buttons on the screen disappear. Some fingerprint readers call themselves a gamepad, so it needs real buttons or sticks. */
    private void lookForController() {
        boolean found = false;
        for (int id : InputDevice.getDeviceIds()) {
            InputDevice d = InputDevice.getDevice(id);
            if (d == null || d.isVirtual()) continue;
            int kinds = d.getSources();
            boolean pad = (kinds & InputDevice.SOURCE_GAMEPAD) == InputDevice.SOURCE_GAMEPAD;
            boolean stick = (kinds & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK;
            if ((pad && d.hasKeys(KeyEvent.KEYCODE_BUTTON_A)[0]) || (stick && d.getMotionRange(MotionEvent.AXIS_X, InputDevice.SOURCE_JOYSTICK) != null)) {
                if (!controller) {
                    int motors = 0;
                    try { motors = Build.VERSION.SDK_INT >= 31 ? TwoMotors.count(d) : d.getVibrator().hasVibrator() ? 1 : 0; } catch (Throwable e) { Log.w("ps2x", "motors", e); }
                    Log.i("ps2x", "controller: " + d.getName() + ", motors that can vibrate: " + motors);
                }
                if (!found) padId = id;
                found = true;
            }
        }
        if (found == controller) return;
        controller = found;
        try { nativeController(found); } catch (Throwable e) { Log.w("ps2x", "controller switch", e); }
    }

    private boolean prepare() {
        try {
            String uri = getSharedPreferences("MainActivity", MODE_PRIVATE).getString("game", "");
            File files = getFilesDir();
            new File(files, "mc0").mkdirs(); // memory card
            ParcelFileDescriptor disc = getContentResolver().openFileDescriptor(Uri.parse(uri), "r");
            Os.setenv("PS2X_DISC_FD", Integer.toString(disc.detachFd()), true);
            Os.setenv("PS2X_BOOT_ELF", MainActivity.bootFile(this).getPath(), true);
            Os.setenv("PS2X_LOG_FILE", MainActivity.reportFile(this).getPath(), true);
            Os.setenv("PS2X_GS_GPU", "1", true);
            Os.setenv("PS2X_GFX_THREAD", "1", true);
            // 30: the game makes 30 steps and 30 pictures per second. 60: its own 60, as on the PS2.
            boolean high = MainActivity.rate(this) == 60;
            Os.setenv("PS2X_FPS", high ? "60" : "30", true);
            Os.setenv("PS2X_GAME_FPS", high ? "60" : "30", true);
            Os.setenv("PS2X_TOUCH_LAYOUT", Integer.toString(MainActivity.layout(this)), true);
            Os.setenv("PS2X_TOUCH_FILE", new File(files, "touch.txt").getPath(), true); // the player's own places and sizes
            Os.setenv("PS2X_SHOW_FPS", MainActivity.counter(this) ? "1" : "0", true);
            Os.setenv("PS2X_SMOOTH", MainActivity.smooth(this) ? "1" : "0", true);
            Os.setenv("PS2X_MSAA", Integer.toString(MainActivity.msaa(this)), true);
            Os.setenv("PS2X_AWAKE", MainActivity.boost(this) ? "1" : "0", true); // FNR3-AWAKE
            Os.setenv("PS2X_WIDE", new String[] {"2", "1", "0"}[MainActivity.picture(this)], true);
            Os.setenv("PS2X_RES", new String[] {"1", "1.5", "2", "2.5"}[MainActivity.resolution(this)], true);
            // The start screen's background: the game keeps its title picture here, once.
            if (!MainActivity.titlePicture(this).isFile() && !MainActivity.titleRaw(this).isFile())
                Os.setenv("PS2X_TITLE_FILE", MainActivity.titleRaw(this).getPath(), true);
            Os.setenv("PS2X_PERF_LOG", "1", true);
            File remote = getExternalFilesDir(null); // tests over the USB cable
            // Only a test started over the cable may use button scripts and test settings. When the player starts the game,
            // what a test left behind is removed: a forgotten script once threw punches by itself.
            if (remote != null && MainActivity.testBuild(this) && getIntent().getBooleanExtra("test", false)) {
                Os.setenv("PS2X_FNR3_REMOTE_DIR", remote.getPath(), true);
                readSettings(new File(remote, "settings.txt"));
                Log.i("ps2x", "[fnr3:test] this is a test: scripts and test settings are on");
            } else {
                if (remote != null) for (String left : new String[] {"cmd.txt", "debug.txt", "settings.txt", "status.txt"}) new File(remote, left).delete();
                // Normal play: the game notes its speed every five seconds (which part of the work took how long, how warm
                // the phone is). Small, in the app's own folder, and it starts again when it gets big.
                if (remote != null) Os.setenv("PS2X_SPEED_FILE", new File(remote, "speed.txt").getPath(), true);
                Log.i("ps2x", "[fnr3:test] normal play: no scripts");
            }
            return MainActivity.bootFile(this).length() > 0;
        } catch (Exception e) {
            Log.e("ps2x", "cannot start the game", e);
            return false;
        }
    }

    /** Test settings (PS2X_NAME=value lines), put there over the USB cable. */
    private void readSettings(File from) {
        if (!from.isFile()) return;
        try (java.io.BufferedReader in = new java.io.BufferedReader(new java.io.FileReader(from))) {
            for (String line; (line = in.readLine()) != null; ) {
                int eq = line.indexOf('=');
                if (line.startsWith("PS2X_") && eq > 0) Os.setenv(line.substring(0, eq), line.substring(eq + 1).trim(), true);
            }
        } catch (Exception e) { Log.w("ps2x", "settings", e); }
    }

    private void hideBars() {
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }
    @Override public void onWindowFocusChanged(boolean focus) { super.onWindowFocusChanged(focus); if (focus) hideBars(); }
}
