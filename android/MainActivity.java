package com.eli.fnr3port;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.util.Log;
import android.view.Gravity;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.io.File;
import java.io.FileInputStream;
import java.io.InputStream;
import java.io.OutputStream;

/** Choose the game file (phone storage or SD card) and the picture rate, then play. */
public class MainActivity extends Activity {
    static { System.loadLibrary("porttest"); }
    static native String nativeCheckGame(int fd);          // "OK\n..." or "NO\n..."
    static native String nativeStorageSpeed(int fd, int seed);

    static native String nativeUnpackProgram(int fd, String path); // "" or what went wrong

    private static final int PICK = 1, SAVE = 2, PICTURE = 3;
    private static final String KEY = "game";
    private Backdrop view;
    private TextView title, text;
    private Button play, choose, report, help, slow, fast, icon, shape, size, touch, number, edges, look, samples, power;
    private LinearLayout touchRow, rateRow, lookRow;
    private SharedPreferences saved;
    private int job;
    private static final int PLAIN = 0xD92B110B, CHOSEN = 0xFFE9A42B, RED = 0xFFC4161C; // the colours of the game's own menus

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        saved = getSharedPreferences("MainActivity", MODE_PRIVATE);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 28) {
            WindowManager.LayoutParams p = getWindow().getAttributes();
            p.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            getWindow().setAttributes(p);
        }
        view = new Backdrop(this);

        final LinearLayout panel = new LinearLayout(this);
        panel.setOrientation(LinearLayout.VERTICAL);
        panel.setPadding(dp(18), dp(14), dp(18), dp(16));
        GradientDrawable back = new GradientDrawable();
        back.setColor(0x99120604);
        back.setCornerRadius(dp(12));
        panel.setBackground(back);
        title = label(21, 0xFFF6B73C);
        title.setTypeface(null, android.graphics.Typeface.BOLD);
        text = label(14, 0xFFF1E4D8);
        text.setLineSpacing(0, 1.1f);
        text.setPadding(0, dp(3), 0, dp(12));

        slow = button("30 FPS");
        fast = button("60 FPS");
        slow.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) { chooseRate(30); } });
        fast.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) {
            chooseRate(60);
            toast("60 is for fast phones. If the game feels slow, choose 30.");
        } });
        size = button(""); // how fine the picture is drawn
        size.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) {
            saved.edit().putInt("resolution", (resolution(MainActivity.this) + 1) % 4).apply();
            showRate();
        } });
        touch = button(""); // which buttons are on the screen
        touch.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) {
            saved.edit().putInt("layout", (layout(MainActivity.this) + 1) % 3).apply();
            showTouch();
        } });
        shape = button("");
        shape.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) {
            saved.edit().putInt("picture", (picture(MainActivity.this) + 1) % 3).apply();
            showTouch();
        } });
        number = button(""); // the FPS counter in the game
        number.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) {
            saved.edit().putBoolean("counter", !counter(MainActivity.this)).apply();
            showTouch();
        } });
        look = button(""); // resolution and edges together
        look.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) {
            int next = (preset(MainActivity.this) + 1) % 4; // Custom is -1, so Low comes after it
            saved.edit().putInt("resolution", next).putBoolean("smooth", next != 0).putInt("msaa", next == 3 ? 4 : 0).apply();
            showRate();
            showTouch();
            if (next == 3) toast("Ultra is for fast phones. If the FPS drop or the phone gets hot, choose High or Medium.");
        } });
        samples = button(""); // anti-aliasing while the picture is drawn: off, 2x, 4x
        samples.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) {
            int now = msaa(MainActivity.this);
            saved.edit().putInt("msaa", now == 0 ? 2 : now == 2 ? 4 : 0).apply();
            showTouch();
        } });
        power = button(""); // FNR3-AWAKE: keeps the phone's processor at full speed while the game runs
        power.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) {
            saved.edit().putBoolean("boost", !boost(MainActivity.this)).apply();
            showTouch();
            if (!boost(MainActivity.this)) toast("Boost off saves battery, but the game can get slow, mostly in the menus.");
        } });
        edges = button(""); // soft edges
        edges.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) {
            saved.edit().putBoolean("smooth", !smooth(MainActivity.this)).apply();
            showTouch();
        } });
        play = button("PLAY");
        play.setTextSize(19);
        play.setTypeface(null, android.graphics.Typeface.BOLD);
        paint(play, RED, Color.WHITE);
        play.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) { play(); } });
        choose = button("");
        choose.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) { pick(); } });
        help = button("Help");
        help.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) { showHelp(); } });
        icon = button("Home icon");
        icon.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) { pickPicture(); } });
        report = button("Save report");
        report.setOnClickListener(new View.OnClickListener() { @Override public void onClick(View v) { askReportPlace(); } });

        panel.addView(title);
        panel.addView(text);
        panel.addView(rateRow = row(slow, fast, look, power));
        panel.addView(touchRow = row(touch, shape));
        panel.addView(lookRow = row(size, edges, samples, number));
        LinearLayout.LayoutParams playAt = new LinearLayout.LayoutParams(-1, dp(52));
        playAt.bottomMargin = dp(8);
        panel.addView(play, playAt);
        LinearLayout last = row(choose, help, icon, report);
        last.setPadding(0, 0, 0, 0);
        panel.addView(last);

        ScrollView scroll = new ScrollView(this);
        scroll.addView(panel);
        FrameLayout root = new FrameLayout(this);
        root.addView(view);
        final FrameLayout.LayoutParams at = new FrameLayout.LayoutParams(dp(420), -2, Gravity.CENTER_VERTICAL | Gravity.START);
        at.setMargins(dp(24), dp(12), dp(24), dp(12));
        root.addView(scroll, at);
        scroll.setOnApplyWindowInsetsListener(new View.OnApplyWindowInsetsListener() {
            @Override public WindowInsets onApplyWindowInsets(View v, WindowInsets in) { // stay clear of the camera hole
                int left = Build.VERSION.SDK_INT >= 28 && in.getDisplayCutout() != null ? in.getDisplayCutout().getSafeInsetLeft() : 0;
                at.leftMargin = dp(24) + left;
                v.setLayoutParams(at);
                return in;
            }
        });
        setContentView(root);
        hideBars();
        showRate();
        showTouch();
        // A file can also be handed over directly, which is used for tests over the USB cable.
        if (getIntent().getData() != null) saved.edit().putString(KEY, getIntent().getData().toString()).apply();
        int asked = getIntent().getIntExtra("fps", 0); // tests over the USB cable
        if (asked == 30 || asked == 60) chooseRate(asked);
        int askedLayout = getIntent().getIntExtra("layout", -1);
        if (askedLayout >= 0 && askedLayout < 3) { saved.edit().putInt("layout", askedLayout).apply(); showTouch(); }
        int askedSize = getIntent().getIntExtra("resolution", -1);
        if (askedSize >= 0 && askedSize < 4) { saved.edit().putInt("resolution", askedSize).apply(); showRate(); }
        int askedSamples = getIntent().getIntExtra("msaa", -1);
        if (askedSamples >= 0) saved.edit().putInt("msaa", askedSamples).apply();
        if (getIntent().hasExtra("smooth")) saved.edit().putBoolean("smooth", getIntent().getBooleanExtra("smooth", true)).apply();
        if (getIntent().hasExtra("boost")) saved.edit().putBoolean("boost", getIntent().getBooleanExtra("boost", true)).apply();
        showRate();
        showTouch();
        if (saved.contains(KEY)) check(); else welcome();
        if (getIntent().getBooleanExtra("help", false)) showHelp(); // tests over the USB cable
    }

    private int dp(float v) { return Math.round(v * getResources().getDisplayMetrics().density); }
    private TextView label(float size, int color) {
        TextView t = new TextView(this);
        t.setTextSize(size);
        t.setTextColor(color);
        t.setMaxWidth(dp(470));
        return t;
    }
    private Button button(String name) {
        Button b = new Button(this);
        b.setText(name);
        b.setAllCaps(false);
        b.setTextSize(14);
        b.setSingleLine(true);
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setPadding(dp(6), 0, dp(6), 0);
        b.setBackground(new GradientDrawable());
        b.setStateListAnimator(null);
        paint(b, PLAIN, 0xFFFBEFE3);
        return b;
    }
    private void paint(Button b, int color, int letters) {
        GradientDrawable d = (GradientDrawable) b.getBackground();
        d.setColor(color);
        d.setCornerRadius(dp(7));
        d.setStroke(dp(1), color == PLAIN ? 0x80E9A42B : color);
        b.setTextColor(letters);
    }
    private void choose(Button b, boolean on) { paint(b, on ? CHOSEN : PLAIN, on ? 0xFF1B0B05 : 0xFFFBEFE3); }
    /** Buttons beside each other over the whole width, the longer names with more room. */
    private LinearLayout row(Button... buttons) {
        LinearLayout l = new LinearLayout(this);
        l.setPadding(0, 0, 0, dp(8));
        for (int i = 0; i < buttons.length; ++i) {
            LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(-2, dp(42), 1);
            if (i + 1 < buttons.length) p.rightMargin = dp(8);
            l.addView(buttons[i], p);
        }
        return l;
    }

    /** Pictures per second, 30 or 60. The game reads it when it starts. */
    static int rate(Activity a) { return a.getSharedPreferences("MainActivity", MODE_PRIVATE).getInt("fps", 30) == 60 ? 60 : 30; }

    private void chooseRate(int fps) {
        saved.edit().putInt("fps", fps).apply();
        showRate();
    }

    private void showRate() {
        boolean high = rate(this) == 60;
        choose(slow, !high);
        choose(fast, high);
        look.setText("Graphics: " + (preset(this) < 0 ? "Custom" : LOOKS[preset(this)]));
        size.setText("Resolution: " + new String[] {"480", "720", "900", "1080"}[resolution(this)]);
    }

    /** 0: punch buttons, 1: punch stick, 2: all PS2 buttons. */
    static int layout(Activity a) { return Math.max(0, Math.min(2, a.getSharedPreferences("MainActivity", MODE_PRIVATE).getInt("layout", 0))); }
    /** 0: the fight fills the whole screen, 1: 16:9 (both with the game's own Widescreen option), 2: 4:3 as on an old TV. */
    static int picture(Activity a) { return Math.max(0, Math.min(2, a.getSharedPreferences("MainActivity", MODE_PRIVATE).getInt("picture", 0))); }

    /** 0: 480 (the PS2's own picture), 1: 720, 2: 900, 3: 1080 lines. */
    static int resolution(Activity a) { return Math.max(0, Math.min(3, a.getSharedPreferences("MainActivity", MODE_PRIVATE).getInt("resolution", 0))); }

    /** Whether the FPS counter is shown while the game runs. */
    static boolean counter(Activity a) { return a.getSharedPreferences("MainActivity", MODE_PRIVATE).getBoolean("counter", true); }

    /** Whether the edges in the picture are made soft. */
    static boolean smooth(Activity a) { return a.getSharedPreferences("MainActivity", MODE_PRIVATE).getBoolean("smooth", resolution(a) != 0); }
    static final String[] LOOKS = {"Low", "Medium", "High", "Ultra"};
    /** 0 to 3: Low (480, original edges), Medium (720), High (900), Ultra (1080 and MSAA 4x), all three with FXAA. -1: a mix of the player's own. */
    static int preset(Activity a) { return smooth(a) == (resolution(a) != 0) && msaa(a) == (resolution(a) == 3 ? 4 : 0) ? resolution(a) : -1; }
    /** 0: off, 2 or 4 samples in every dot. */
    static int msaa(Activity a) { int n = a.getSharedPreferences("MainActivity", MODE_PRIVATE).getInt("msaa", 0); return n == 2 || n == 4 ? n : 0; }

    /** Whether the game keeps the processor busy so the phone does not slow it down (on unless the player turns it off). */
    static boolean boost(Activity a) { return a.getSharedPreferences("MainActivity", MODE_PRIVATE).getBoolean("boost", true); }

    private void showTouch() {
        power.setText(boost(this) ? "Boost: on" : "Boost: off");
        look.setText("Graphics: " + (preset(this) < 0 ? "Custom" : LOOKS[preset(this)]));
        samples.setText(msaa(this) == 0 ? "MSAA: off" : "MSAA: " + msaa(this) + "x");
        edges.setText(smooth(this) ? "FXAA: on" : "FXAA: off");
        number.setText(counter(this) ? "FPS: shown" : "FPS: hidden");
        touch.setText("Controls: " + new String[] {"punch buttons", "punch stick", "PS2 buttons"}[layout(this)]);
        shape.setText(new String[] {"Picture: full screen", "Picture: 16:9", "Picture: 4:3"}[picture(this)]);
    }

    /** The player's own picture as the icon on the home screen. The picture stays on this phone. */
    private void pickPicture() {
        android.content.pm.ShortcutManager m = getSystemService(android.content.pm.ShortcutManager.class);
        if (m == null || !m.isRequestPinShortcutSupported()) { toast("This phone's home screen does not allow it."); return; }
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("image/*");
        try { startActivityForResult(i, PICTURE); }
        catch (ActivityNotFoundException e) { toast("This phone has no file chooser."); }
    }

    private void toast(String t) { android.widget.Toast.makeText(this, t, android.widget.Toast.LENGTH_LONG).show(); }

    private void makeIcon(Uri picture) {
        try {
            android.graphics.BitmapFactory.Options o = new android.graphics.BitmapFactory.Options();
            o.inJustDecodeBounds = true;
            try (InputStream in = getContentResolver().openInputStream(picture)) { android.graphics.BitmapFactory.decodeStream(in, null, o); }
            o.inSampleSize = 1;
            while (Math.min(o.outWidth, o.outHeight) / (o.inSampleSize * 2) >= 432) o.inSampleSize *= 2;
            o.inJustDecodeBounds = false;
            android.graphics.Bitmap b;
            try (InputStream in = getContentResolver().openInputStream(picture)) { b = android.graphics.BitmapFactory.decodeStream(in, null, o); }
            if (b == null) { toast("This picture cannot be opened."); return; }
            // The home screen shows the middle two thirds of the 432 points. A tall picture keeps its middle, all of its width.
            android.graphics.Bitmap out = android.graphics.Bitmap.createBitmap(432, 432, android.graphics.Bitmap.Config.ARGB_8888);
            android.graphics.Canvas c = new android.graphics.Canvas(out);
            int side = Math.min(b.getWidth(), b.getHeight()), x = (b.getWidth() - side) / 2, y = (b.getHeight() - side) / 2;
            android.graphics.Rect from = new android.graphics.Rect(x, y, x + side, y + side);
            android.graphics.Paint smooth = new android.graphics.Paint(android.graphics.Paint.FILTER_BITMAP_FLAG);
            c.drawBitmap(b, from, new android.graphics.Rect(0, 0, 432, 432), smooth); // behind, for the edges
            c.drawColor(0x99000000);
            c.drawBitmap(b, from, new android.graphics.Rect(60, 60, 372, 372), smooth);
            android.content.pm.ShortcutManager m = getSystemService(android.content.pm.ShortcutManager.class);
            android.content.pm.ShortcutInfo info = new android.content.pm.ShortcutInfo.Builder(this, "icon" + System.currentTimeMillis())
                    .setShortLabel("Fight Night 3").setIcon(android.graphics.drawable.Icon.createWithAdaptiveBitmap(out))
                    .setIntent(new Intent(Intent.ACTION_MAIN).setClass(this, MainActivity.class)).build();
            m.requestPinShortcut(info, null);
            toast("If no icon appears, allow \"Home screen shortcuts\" for Fight Night 3 in the phone's app settings.");
        } catch (Exception e) {
            Log.w("porttest", "home icon", e);
            toast("This picture cannot be used.");
        }
    }

    private void show(String head, String body, String chooseName, boolean canPlay) {
        title.setText(head);
        text.setText(body);
        choose.setText(chooseName);
        play.setVisibility(canPlay ? View.VISIBLE : View.GONE);
        rateRow.setVisibility(canPlay ? View.VISIBLE : View.GONE);
        touchRow.setVisibility(canPlay ? View.VISIBLE : View.GONE);
        lookRow.setVisibility(canPlay ? View.VISIBLE : View.GONE);
        icon.setVisibility(canPlay ? View.VISIBLE : View.GONE);
        report.setVisibility(reportFile(this).length() > 0 ? View.VISIBLE : View.GONE);
        Log.i("porttest", head + " | " + body.replace('\n', '|'));
    }

    /** Only builds whose version name ends in "test" listen to test scripts and test settings. A release never does. */
    static boolean testBuild(Activity a) {
        try { return a.getPackageManager().getPackageInfo(a.getPackageName(), 0).versionName.endsWith("test"); }
        catch (Exception e) { return false; }
    }

    private void welcome() {
        show("Welcome", "Please choose your own copy of Fight Night Round 3 for PS2 (the .iso file).\n"
                + "It can be on your phone or on your SD card. The app only reads it and never changes it.", "Choose game file", false);
    }

    private static final String[] HELP = {
        "What you need", "Your own Fight Night Round 3 disc for PS2 (USA version, SLUS-21383), copied to one .iso file. "
            + "The app has no game file inside and does not download one. The file is about 4.5 GB, on the phone or on an SD card.",
        "Start", "1. Tap Choose game file and pick your .iso file.\n2. Wait a few seconds while the app checks it.\n3. Tap Play. The first screen can take up to a minute.",
        "30 or 60 FPS", "30 is right for most phones. 60 is for fast phones only. The number at the bottom of the screen shows the FPS while you play: white is fine, yellow and red mean it dropped. If it drops often, choose 30 or a lower resolution. It may drop for a moment while a fight loads. The FPS button shows or hides it.",
        "Boost", "On keeps the phone's processor at full speed while you play, which helps the game stay smooth, also in the menus and on battery. "
            + "It uses more battery and the phone gets a little warmer. Off saves battery, but the game can get slow. Change it before you tap Play.",
        "Graphics", "One button for the whole look. Low: for slow phones. Medium: right for most phones. High: sharper. Ultra: the sharpest, for fast phones. "
            + "Custom means that you chose the resolution, FXAA or MSAA yourself.",
        "Resolution", "480 is what the PS2 drew: the lightest one, best for slow phones. 720, 900 and 1080 make the boxers and the ring sharper. "
            + "If the phone gets hot or the FPS drop, choose a lower one. Change it before you tap Play.",
        "FXAA", "On softens the stair steps at the edges of the boxers, the ropes and the audience. Off shows the picture just as it is drawn and is a little lighter for the phone.",
        "MSAA", "Also makes edges smooth, but while the picture is drawn: the outlines of the boxers, the ring and the ropes get cleaner. 4x is better than 2x and works the phone harder. "
            + "You can use it together with FXAA. If the FPS drop, turn it off. On a phone that cannot do it, nothing changes.",
        "Menus", "The menus have their own buttons. Arrows: move. \u2715: select. \u25B3: back. \u25A1: help. START: accept, or skip a film. L1 and R1: the next page, where the game shows them.",
        "Fighting", "Move with your left thumb: it works wherever your thumb lands at the bottom left. Hold Lean / body while you punch to hit the body. "
            + "Signature is the strong punch. Illegal blow (\u25CB) is the boxer's own dirty trick: a head butt, an elbow or a back hand. With Lean / body held it goes to the body: a knee or a low blow. Taunt (\u25A1) only shows off, so keep your distance. While the fight is paused it selects (\u2715), and Clinch goes back (\u25B3).",
        "Controls", "Tap the Controls button to change it. Punch buttons: one tap, one punch. Punch stick: push up and to a side for a straight, side and then up for a hook, down and then up for an uppercut. "
            + "PS2 buttons: like the original controller. The eye makes the buttons invisible, but they still work.",
        "Your own buttons", "In the game, tap the sliders at the top right. The game waits. Drag a button to move it. Tap one and use the Size bar to change only that one, "
            + "or use the bar first to change all of them. Opacity makes them clearer or fainter. Done keeps it, Reset brings the first layout back.",
        "Picture", "Full screen: the game fills the whole screen, and the fight shows more of the ring left and right. 16:9: narrower, with thin black edges. 4:3: the picture of an old TV. "
            + "Menus are stretched to the same shape, and the opening films fill it too. Change it before you tap Play.",
        "Home icon", "Pick a picture from your phone, and the app gets a second icon with it on your home screen.",
        "Knocked down?", "Two rings marked L and R appear. Move both sticks to bring them onto the red ring in the middle, before the count reaches 10.",
        "Controller", "Connect a USB or Bluetooth controller at any time. The buttons on the screen disappear, and they come back when you disconnect it or touch the screen. If your controller has motors, it vibrates as on the PS2. You can turn that off in the game's own Options.",
        "Stop playing", "Close the app from the list of recent apps. Your progress is kept only after the game says Save Successful.",
        "About", "Fight Night 3 PS2 - Unofficial Recomp for Android. A free fan project, not made, approved or supported by Electronic Arts or Sony. "
            + "It has none of the game's pictures, sound or films inside: they are read from your own disc copy. "
            + "Built on PS2Recomp by ran-j and contributors, under the GNU GPL 3.0. The source code is on the project's GitHub page.",
        "If something goes wrong", "Open the app again and tap Save report. It makes a small text file about the last game. Send it with a short note: what you did and what you saw.",
    };

    private void showHelp() {
        LinearLayout list = new LinearLayout(this);
        list.setOrientation(LinearLayout.VERTICAL);
        list.setPadding(dp(24), dp(8), dp(24), dp(16));
        for (int i = 0; i < HELP.length; i += 2) {
            TextView head = label(16, Color.WHITE), body = label(15, 0xFFD5DCEB);
            head.setTypeface(null, android.graphics.Typeface.BOLD);
            head.setPadding(0, dp(10), 0, dp(2));
            head.setText(HELP[i]);
            body.setText(HELP[i + 1]);
            body.setMaxWidth(dp(640));
            body.setLineSpacing(0, 1.15f);
            list.addView(head);
            list.addView(body);
            if (HELP[i].equals("Fighting")) { // what the icons mean
                android.widget.ImageView legend = new android.widget.ImageView(this);
                legend.setImageResource(getResources().getIdentifier("legend", "drawable", getPackageName()));
                legend.setAdjustViewBounds(true);
                legend.setMaxWidth(dp(560));
                legend.setPadding(0, dp(8), 0, dp(4));
                list.addView(legend, new LinearLayout.LayoutParams(-2, -2));
            }
        }
        ScrollView scroll = new ScrollView(this);
        scroll.addView(list);
        android.app.AlertDialog d = new android.app.AlertDialog.Builder(this, android.R.style.Theme_DeviceDefault_Dialog_Alert)
                .setTitle("Help").setView(scroll).setPositiveButton("Close", null).create();
        d.setOnDismissListener(new android.content.DialogInterface.OnDismissListener() {
            @Override public void onDismiss(android.content.DialogInterface x) { hideBars(); }
        });
        d.show();
    }

    private void pick() {
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*"); // phones do not agree on what type an .iso file is
        try { startActivityForResult(i, PICK); }
        catch (ActivityNotFoundException e) { show("Problem", "This phone has no file chooser.", "Try again", false); }
    }

    @Override protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (result != RESULT_OK || data == null || data.getData() == null) return;
        if (request == SAVE) { saveReport(data.getData()); return; }
        if (request == PICTURE) { makeIcon(data.getData()); return; }
        if (request != PICK) return;
        Uri uri = data.getData();
        try { getContentResolver().takePersistableUriPermission(uri, Intent.FLAG_GRANT_READ_URI_PERMISSION); }
        catch (SecurityException e) { Log.w("porttest", "the choice cannot be remembered", e); }
        saved.edit().putString(KEY, uri.toString()).apply();
        check();
    }

    private static String place(Uri uri) {
        String id = uri.getLastPathSegment();
        if (id == null || !"com.android.externalstorage.documents".equals(uri.getAuthority())) return "";
        return id.startsWith("primary:") || id.startsWith("home:") ? "Phone storage" : "SD card";
    }

    private void check() {
        final Uri uri = Uri.parse(saved.getString(KEY, ""));
        final int mine = ++job;
        show("Checking your game file...", "This takes a few seconds.", "Change file", false);
        new Thread(new Runnable() { @Override public void run() {
            String answer;
            try {
                ParcelFileDescriptor f = getContentResolver().openFileDescriptor(uri, "r");
                try {
                    answer = nativeCheckGame(f.getFd());
                    if (answer.startsWith("OK")) {
                        String where = place(uri);
                        if (!where.isEmpty()) answer += "\nPlace: " + where;
                        String problem = nativeUnpackProgram(f.getFd(), bootFile(MainActivity.this).getPath());
                        if (!problem.isEmpty()) answer = "NO\n" + problem;
                    }
                } finally { f.close(); }
            } catch (Exception e) {
                Log.w("porttest", "open failed", e);
                answer = "NO\nThe file could not be opened. Was it moved, or is the SD card out?\nPlease choose it again.";
            }
            final String a = answer;
            runOnUiThread(new Runnable() { @Override public void run() {
                if (mine != job || isDestroyed()) return;
                boolean ok = a.startsWith("OK");
                show(ok ? "Your game is ready" : "This file does not work", a.substring(a.indexOf('\n') + 1), "Change file", ok);
                if (ok && getIntent().getBooleanExtra("play", false) && (getIntent().getFlags() & Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) == 0) { getIntent().removeExtra("play"); play(); } // tests over the USB cable
            } });
        } }, "check").start();
    }

    static File bootFile(Activity a) { return new File(a.getFilesDir(), "SLUS_213.83"); }
    static File reportFile(Activity a) { return new File(a.getFilesDir(), "report.txt"); }

    /** The game takes the screen's size once, when it starts. Behind the lock screen that size is wrong, so it waits here. */
    private boolean screenReady() {
        android.app.KeyguardManager lock = (android.app.KeyguardManager) getSystemService(KEYGUARD_SERVICE);
        return hasWindowFocus() && (lock == null || !lock.isKeyguardLocked()) && view.getWidth() > view.getHeight();
    }

    private void play() {
        play.setEnabled(false);
        if (!screenReady()) {
            view.postDelayed(new Runnable() { @Override public void run() { if (!isDestroyed() && !isFinishing()) play(); } }, 400);
            return;
        }
        // "test" comes only from a test over the cable, not when the app is opened again from the list of recent apps.
        boolean test = testBuild(this) && getIntent().getBooleanExtra("test", false) && (getIntent().getFlags() & Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) == 0;
        getIntent().removeExtra("test");
        startActivity(new Intent(this, GameActivity.class).putExtra("test", test));
    }

    private void askReportPlace() {
        Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("text/plain");
        i.putExtra(Intent.EXTRA_TITLE, "game report.txt");
        try { startActivityForResult(i, SAVE); }
        catch (ActivityNotFoundException e) { show("Problem", "This phone has no file chooser.", "Try again", false); }
    }

    private void saveReport(final Uri to) {
        new Thread(new Runnable() { @Override public void run() {
            String answer = "The report is saved.";
            try {
                InputStream in = new FileInputStream(reportFile(MainActivity.this));
                OutputStream out = getContentResolver().openOutputStream(to);
                byte[] part = new byte[65536];
                for (int n; (n = in.read(part)) > 0; ) out.write(part, 0, n);
                out.close();
                in.close();
            } catch (Exception e) {
                Log.w("porttest", "saving the report failed", e);
                answer = "The report could not be saved.";
            }
            final String a = answer;
            runOnUiThread(new Runnable() { @Override public void run() {
                android.widget.Toast.makeText(MainActivity.this, a, android.widget.Toast.LENGTH_LONG).show();
            } });
        } }, "report").start();
    }

    private void hideBars() {
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_FULLSCREEN
                | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION | View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }
    @Override public void onWindowFocusChanged(boolean focus) { super.onWindowFocusChanged(focus); if (focus) hideBars(); }
    @Override protected void onResume() {
        super.onResume();
        play.setEnabled(true);
        view.load();
    }

    static File titlePicture(Activity a) { return new File(a.getFilesDir(), "title.jpg"); }
    static File titleRaw(Activity a) { return new File(a.getFilesDir(), "title.raw"); }

    /**
     * Behind the menu: the game's own title screen. It is not part of this app: the game keeps it on this phone the first
     * time it shows it (GameActivity, PS2X_TITLE_FILE). Before that there is only a plain dark red ground.
     */
    private static final class Backdrop extends View {
        private final Activity a;
        private android.graphics.Bitmap picture, soft;
        private boolean loading;
        private final android.graphics.Paint smooth = new android.graphics.Paint(android.graphics.Paint.FILTER_BITMAP_FLAG | android.graphics.Paint.DITHER_FLAG);
        private final android.graphics.Paint fade = new android.graphics.Paint();

        Backdrop(Activity a) { super(a); this.a = a; }

        void load() {
            if (picture != null || loading) return;
            loading = true;
            new Thread(new Runnable() { @Override public void run() {
                android.graphics.Bitmap b = null;
                try {
                    if (titleRaw(a).isFile()) keep();
                    if (titlePicture(a).isFile()) b = android.graphics.BitmapFactory.decodeFile(titlePicture(a).getPath());
                } catch (Throwable e) { Log.w("porttest", "title picture", e); }
                final android.graphics.Bitmap found = b;
                a.runOnUiThread(new Runnable() { @Override public void run() {
                    loading = false;
                    if (found == null) return;
                    picture = found;
                    soft = android.graphics.Bitmap.createScaledBitmap(android.graphics.Bitmap.createScaledBitmap(found, 160, 72, true), 20, 9, true);
                    invalidate();
                } });
            } }, "title").start();
        }

        /** The game leaves plain pixels (width, height, RGBA); a small .jpg is kept instead. */
        private void keep() throws Exception {
            File raw = titleRaw(a), part = new File(raw.getPath() + ".jpg");
            try (java.io.RandomAccessFile f = new java.io.RandomAccessFile(raw, "r")) {
                int w = Integer.reverseBytes(f.readInt()), h = Integer.reverseBytes(f.readInt());
                if (w < 64 || h < 64 || w > 8192 || h > 8192 || f.length() != 8 + 4L * w * h) { raw.delete(); return; }
                android.graphics.Bitmap b = android.graphics.Bitmap.createBitmap(w, h, android.graphics.Bitmap.Config.ARGB_8888);
                b.copyPixelsFromBuffer(f.getChannel().map(java.nio.channels.FileChannel.MapMode.READ_ONLY, 0, f.length()).position(8));
                try (OutputStream out = new java.io.FileOutputStream(part)) { b.compress(android.graphics.Bitmap.CompressFormat.JPEG, 93, out); }
            }
            if (part.renameTo(titlePicture(a))) raw.delete();
        }

        @Override protected void onDraw(android.graphics.Canvas c) {
            int w = getWidth(), h = getHeight();
            if (picture == null) {
                fade.setXfermode(null);
                fade.setShader(new android.graphics.LinearGradient(0, 0, w, h, new int[] {0xFF1A0604, 0xFF5A130C, 0xFF160503}, null, android.graphics.Shader.TileMode.CLAMP));
                c.drawRect(0, 0, w, h, fade);
                return;
            }
            // The same picture, very soft and dark, over the whole screen, and the sharp one on the right in about its own shape.
            c.drawBitmap(soft, null, new android.graphics.Rect(0, 0, w, h), smooth);
            c.drawColor(0x8C0A0302);
            int wide = Math.min(w, h * 3 / 2), left = w - wide;
            int layer = c.saveLayer(left, 0, w, h, null);
            c.drawBitmap(picture, null, new android.graphics.Rect(left, 0, w, h), smooth);
            fade.setXfermode(new android.graphics.PorterDuffXfermode(android.graphics.PorterDuff.Mode.DST_IN));
            fade.setShader(new android.graphics.LinearGradient(left, 0, left + wide * 0.35f, 0, 0x00000000, 0xFF000000, android.graphics.Shader.TileMode.CLAMP));
            c.drawRect(left, 0, w, h, fade);
            c.restoreToCount(layer);
        }
    }
}
