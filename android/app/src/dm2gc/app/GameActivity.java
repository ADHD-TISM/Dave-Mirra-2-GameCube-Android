package dm2gc.app;

import android.app.Activity;
import android.os.Build;
import android.os.Bundle;
import android.view.Gravity;
import android.view.InputDevice;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.WindowManager;
import android.widget.TextView;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;

/** Test app: plays Dave Mirra 2 (GameCube) from files the PC setup put in the app's folder:
 *  Android/data/dm2gc.app/files/game.iso and libgame.so (the game code, built from the
 *  player's own disc on their PC; never published). The process ends when the game ends. */
public class GameActivity extends Activity implements TouchPad.Sink {
    // GameCube pad bits (runtime/pad.c)
    static final int B_LEFT = 1, B_RIGHT = 2, B_DOWN = 4, B_UP = 8, B_Z = 0x10, B_R = 0x20, B_L = 0x40,
                     B_A = 0x100, B_B = 0x200, B_X = 0x400, B_Y = 0x800, B_START = 0x1000;
    static final int B_SELECT = 0x10000;    // the app's own button (with Start: the menu), never sent to the game
    private static boolean started;
    private static boolean menuOpen;        // the in-game menu is up and the game is held
    private static String section = "Game";
    private boolean confirmExit;
    private android.widget.FrameLayout gameRoot;
    private SurfaceView gameView;
    private View menu;
    private static long menuSince;          // when the game was last held (static: a recreated screen keeps it)
    private long startSince, startUntil;
    private int keys;                       // buttons held on keys (pad buttons and keyboard)
    private float sx, sy, cx, cy, lt, rt, hatX, hatY;
    private int touchButtons; private float touchX, touchY;   // the on-screen controls
    private TouchPad touch;

    @Override protected void onCreate(Bundle b) {
        super.onCreate(b);
        self = this;
        appContext = getApplicationContext();
        SaveService.swiped = false;   // on screen again
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        if (Build.VERSION.SDK_INT >= 28)
            getWindow().getAttributes().layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        sixtyHz();
        File dir = getExternalFilesDir(null);
        File iso = new File(dir, "game.iso"), lib = new File(dir, "libgame.so");
        // the PC launcher's Install on phone copies the pack here over USB (adb), then starts the app: import it, then delete it
        File fromPc = new File(dir, PC_PACK);
        // (a screen made again mid-import skips this and shows the import's progress)
        if (!started && importing == null && fromPc.isFile()) { startImport(android.net.Uri.fromFile(fromPc), fromPc); return; }
        // testing: files pushed with adb start the game at once; else the imported game pack, from the start screen
        // unchecked files: test (debuggable) builds only, and never mid-import
        boolean testBuild = (getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0;
        if (testBuild && !started && importing == null && iso.isFile() && lib.isFile()) { play(dir, iso, lib, true); return; }
        if (started && playing) { play(dir, new File(Pack.dir(this), "game.iso"), new File(Pack.dir(this), "libgame.so"), false); return; }
        startScreen(null);
        // test builds only: adb shell am start -n dm2gc.app/.GameActivity --es import <file in the app's own files folder>
        String t = getIntent().getStringExtra("import");
        if (t != null && t.matches("[A-Za-z0-9_-][A-Za-z0-9._-]*") && (getApplicationInfo().flags & android.content.pm.ApplicationInfo.FLAG_DEBUGGABLE) != 0)
            startImport(android.net.Uri.fromFile(new File(dir, t)), null);
    }

    private static final int PICK = 1;
    static final String PC_PACK = "pack-from-pc.zip";   // dm2gclauncher.py install-phone's name for it
    private static volatile boolean playing;       // the game screen is up: no import from now on (the process ends with the game)
    private static void ui(Runnable r) { new android.os.Handler(android.os.Looper.getMainLooper()).post(r); }
    private static volatile String importing;      // progress text while an import runs (survives a recreated screen)
    private TextView status;
    private Look.Bar bar;
    private static volatile float importPart = -1;   // the import's done part, -1 when its size is not known

    private static final android.widget.FrameLayout.LayoutParams at(int w, int h, int gravity, float left, float top, float right, float bottom) {
        android.widget.FrameLayout.LayoutParams p = new android.widget.FrameLayout.LayoutParams(w, h, gravity);
        p.setMargins(Look.px(left), Look.px(top), Look.px(right), Look.px(bottom));
        return p;
    }

    /** A page: the sky, and the page's own views kept clear of the camera cut-out. */
    private android.widget.FrameLayout page() {
        Look.scale(this);
        android.widget.FrameLayout root = new android.widget.FrameLayout(this);
        root.addView(new Look.Sky(this));
        android.widget.FrameLayout front = new android.widget.FrameLayout(this);
        root.addView(front);
        avoidCutout(root, front);
        setContentView(root);
        fullScreen(root);
        return front;
    }

    private static void avoidCutout(View root, View front) {
        root.setOnApplyWindowInsetsListener((v, in) -> {
            if (Build.VERSION.SDK_INT >= 28 && in.getDisplayCutout() != null) {
                android.view.DisplayCutout c = in.getDisplayCutout();
                front.setPadding(c.getSafeInsetLeft(), c.getSafeInsetTop(), c.getSafeInsetRight(), c.getSafeInsetBottom());
            }
            return in;
        });
    }

    private static void fullScreen(View v) {
        v.setSystemUiVisibility(View.SYSTEM_UI_FLAG_FULLSCREEN | View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                | View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY | View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN | View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION);
    }

    private void pickPack() {
        if (importing != null) return;
        android.content.Intent i = new android.content.Intent(android.content.Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(android.content.Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        i.putExtra(android.content.Intent.EXTRA_MIME_TYPES, new String[] {"application/zip", "application/x-zip-compressed", "application/octet-stream"});
        startActivityForResult(i, PICK);
    }

    /** The home page, as the South Park launcher's: title, a status line, Play (or Import, or Resume), Settings, Quit. */
    private void startScreen(String msg) {
        android.widget.FrameLayout front = page();
        boolean ok = Pack.installed(this);
        android.widget.LinearLayout col = new android.widget.LinearLayout(this);
        col.setOrientation(android.widget.LinearLayout.VERTICAL);
        android.widget.ScrollView sv = new android.widget.ScrollView(this);
        sv.addView(col);
        sv.setVerticalScrollBarEnabled(false);
        front.addView(sv, at(Look.px(560), -2, Gravity.LEFT | Gravity.CENTER_VERTICAL, 72, 0, 0, 0));

        col.addView(Look.label(this, "Dave Mirra Freestyle BMX 2", Look.TITLE, Look.WHITE));
        TextView sub = Look.label(this, "GameCube", Look.BIG, Look.YELLOW);
        sub.setPadding(Look.px(4), 0, 0, Look.px(28));
        col.addView(sub);

        android.widget.LinearLayout line = new android.widget.LinearLayout(this);
        line.setGravity(Gravity.CENTER_VERTICAL);
        View dot = new View(this);
        android.graphics.drawable.GradientDrawable d = new android.graphics.drawable.GradientDrawable();
        d.setShape(android.graphics.drawable.GradientDrawable.OVAL);
        d.setColor(importing != null ? Look.SOFT : ok || started ? Look.GREEN : Look.YELLOW);
        dot.setBackground(d);
        line.addView(dot, new android.widget.LinearLayout.LayoutParams(Look.px(14), Look.px(14)));
        status = Look.label(this, importing != null ? importing : started ? "Game paused" : ok ? "Ready to play" : "First step: import your game pack", Look.BODY, Look.WHITE);
        status.setPadding(Look.px(18), 0, 0, 0);
        line.addView(status);
        col.addView(line);
        String help = msg != null ? msg : ok || started || importing != null ? null
                : "Make it on your PC with the launcher's \"Make Android game pack\", then press \"Install on phone\" with this phone plugged in. Or copy the zip (Dave Mirra 2 GC - Android game pack.zip) to this phone and import it here.";
        if (help != null) {
            TextView h = Look.label(this, help, Look.SMALL, Look.SOFT);
            h.setPadding(0, Look.px(10), 0, 0);
            col.addView(h);
        }

        android.widget.LinearLayout.LayoutParams wide = new android.widget.LinearLayout.LayoutParams(-1, -2);
        wide.topMargin = Look.px(26);
        TextView main = Look.button(this, started ? "Resume game" : ok ? "Play" : "Import game pack", 92, Look.BIG, true, () -> {
            if (importing != null) return;
            if (!ok && !started) { pickPack(); return; }
            File p = Pack.dir(this);
            play(getExternalFilesDir(null), new File(p, "game.iso"), new File(p, "libgame.so"), false);
        });
        col.addView(main, wide);
        android.widget.LinearLayout.LayoutParams row = new android.widget.LinearLayout.LayoutParams(-1, -2);
        row.topMargin = Look.px(16);
        col.addView(Look.button(this, "Settings", 60, Look.BODY, false, () -> { if (importing == null) settingsScreen(); }), row);
        if (ok && !started) col.addView(Look.button(this, "Import another game pack", 60, Look.BODY, false, this::pickPack), row);
        bar = new Look.Bar(this);
        bar.part = importPart;
        bar.setVisibility(importing != null ? View.VISIBLE : View.GONE);
        android.widget.LinearLayout.LayoutParams bp = new android.widget.LinearLayout.LayoutParams(-1, Look.px(8));
        bp.topMargin = Look.px(24);
        col.addView(bar, bp);
        main.requestFocus();

        front.addView(Look.label(this, "Fan project. No game data included.", Look.SMALL, Look.alpha(Look.WHITE, 235)),
                at(-2, -2, Gravity.LEFT | Gravity.BOTTOM, 72, 0, 0, 28));
        TextView quit = Look.button(this, "Quit", 52, Look.BODY, false, () -> {});
        quit.setOnClickListener(v -> {
            if (importing != null) return;
            if (!started) finishAndRemoveTask();
            else if (quit.getText().toString().equals("Quit")) quit.setText("Lose unsaved progress?");   // a second press quits
            else quitGame();
        });
        front.addView(quit, at(-2, -2, Gravity.RIGHT | Gravity.TOP, 0, 36, 64, 0));
        quit.setMinWidth(Look.px(110));
    }

    private void endGame() {
        finishAndRemoveTask();
        Native.quit();
    }

    // A save is many card writes over several frames, and the menu holds the game between frames: quitting
    // then could cut one off. So if the card was written just before the game was held, the game runs on
    // (no sound, no input) under a notice until the card has been quiet for 2 s, then the app closes.
    private static int writes;
    private static long writeAt = -100000, runSince = -1;   // when the count last rose; since when the game runs on to finish (-1: held)
    private static boolean quitting, headlessOn;   // headlessOn: running on in the background to finish a save
    private static long headlessSince;
    private static final android.os.Handler main = new android.os.Handler(android.os.Looper.getMainLooper());
    private static android.content.Context appContext;   // for SaveService, which outlives a screen
    private static boolean noteWrites() {
        int w = Native.cardWrites();
        if (w == writes) return false;
        writes = w; writeAt = android.os.SystemClock.uptimeMillis();
        return true;
    }
    private static final Runnable watch = new Runnable() { @Override public void run() {
        boolean rose = noteWrites();
        long now = android.os.SystemClock.uptimeMillis();
        GameActivity a = self;
        // the game is saving: a foreground service keeps the app alive if it is swiped away; it can only be
        // started while the app is on screen, which is where saves begin. Stopped once the card is quiet.
        if (rose && playing && !headlessOn) SaveService.start(appContext);
        else if (now - writeAt > 2000 && !headlessOn && (!quitting || runSince < 0) && SaveService.stop(appContext)
                 && SaveService.swiped && (a == null || a.isDestroyed())) Native.quit();   // swiped away mid-save: the save is done, end as the swipe meant
        // quiet time counts only while the game runs (held in the background it cannot write);
        // shortcut: 30 s cap of running in case the game keeps writing, e.g. a save the player never finished
        if (quitting && a != null && runSince >= 0 && (now - Math.max(writeAt, runSince) > 2000 || now - runSince > 30000)) { a.endGame(); return; }
        // in the background, the save is done: hold the game again (same quiet time and cap)
        if (headlessOn && !quitting && (now - Math.max(writeAt, headlessSince) > 2000 || now - headlessSince > 30000)) {
            Native.headless(false); headlessOn = false;
            if (menuOpen || !playing) menuSince = Math.max(menuSince, writeAt + 3001);   // held again with the save done
        }
        main.postDelayed(this, 200);
    } };

    private void quitGame() {
        noteWrites();
        if (menuSince - writeAt > 3000) { endGame(); return; }   // no save under way when the game was held
        quitting = true; menuOpen = true;
        if (!playing) {   // the start screen: the game needs its screen back to run
            play(getExternalFilesDir(null), new File(Pack.dir(this), "game.iso"), new File(Pack.dir(this), "libgame.so"), false);
            return;
        }
        showMenu(0);
        android.view.Surface s = gameView.getHolder().getSurface();
        if (s.isValid()) { Native.surface(s); runSince = android.os.SystemClock.uptimeMillis(); }
    }

    // ---- settings: kept on the phone, given to the game as the PC launcher gives them ----
    private android.content.SharedPreferences prefs() { return getSharedPreferences("settings", MODE_PRIVATE); }

    static final int[] SCALES = {1, 2, 3, 4};

    /** The game arguments for the stored settings. */
    private java.util.List<String> settingArgs() {
        android.content.SharedPreferences p = prefs();
        java.util.ArrayList<String> a = new java.util.ArrayList<>();
        a.add("--volume"); a.add(String.valueOf(p.getInt("volume", 2)));
        a.add("--scale"); a.add(String.valueOf(p.getInt("scale", 2)));
        if (p.getBoolean("cpu_tl", false)) a.add("--cpu-tl");
        return a;
    }

    private static String group = "Picture";    // the settings page shown
    private static boolean advanced;              // "More options"

    /** Settings, as the South Park launcher's: Back and a title, a tab for each group, rows in a dark panel.
     *  focus: the view id to give the focus back to after a change redraws the page (gamepad). */
    private void settingsScreen() { settingsScreen(View.NO_ID); }

    private void settingsScreen(int focus) {
        android.content.SharedPreferences p = prefs();
        android.widget.FrameLayout front = page();
        status = null;
        android.widget.LinearLayout top = new android.widget.LinearLayout(this);
        top.setGravity(Gravity.CENTER_VERTICAL);
        TextView back = Look.button(this, "Back", 52, Look.BODY, false, () -> startScreen(null));
        back.setId(1);
        top.addView(back, new android.widget.LinearLayout.LayoutParams(Look.px(110), -2));
        TextView title = Look.label(this, "Settings", Look.BIG, Look.WHITE);
        title.setPadding(Look.px(26), 0, 0, 0);
        top.addView(title);
        front.addView(top, at(-1, -2, Gravity.TOP, 64, 30, 64, 0));

        android.widget.LinearLayout tabs = new android.widget.LinearLayout(this);
        int id = 10;
        for (String g : new String[] {"Picture", "Game"}) {
            TextView t = Look.button(this, g, 52, Look.BODY, false, () -> { group = g; settingsScreen(10 + ("Game".equals(g) ? 1 : 0)); });
            t.setId(id++);
            Look.paint(t, 52, g.equals(group));
            android.widget.LinearLayout.LayoutParams lp = new android.widget.LinearLayout.LayoutParams(-2, -2);
            lp.rightMargin = Look.px(10);
            tabs.addView(t, lp);
        }
        front.addView(tabs, at(-2, -2, Gravity.TOP | Gravity.LEFT, 64, 104, 0, 0));
        TextView more = Look.button(this, advanced ? "Fewer options" : "More options", 52, Look.BODY, false, () -> { advanced = !advanced; settingsScreen(20); });
        more.setId(20);
        front.addView(more, at(-2, -2, Gravity.TOP | Gravity.RIGHT, 0, 104, 64, 0));

        android.widget.LinearLayout rows = new android.widget.LinearLayout(this);
        rows.setOrientation(android.widget.LinearLayout.VERTICAL);
        android.widget.ScrollView sv = new android.widget.ScrollView(this);
        sv.addView(rows);
        Look.panel(sv);
        front.addView(sv, at(-1, -1, Gravity.TOP, 64, 172, 64, 28));
        settingRows(rows, "Game".equals(group), this::settingsScreen);
        View f = focus != View.NO_ID ? front.findViewById(focus) : null;
        (f != null ? f : front.findViewById(10 + ("Game".equals(group) ? 1 : 0))).requestFocus();
    }

    /** The settings themselves (sound, or else picture). redraw: shows the page again with the focus on that id. */
    private void settingRows(android.widget.LinearLayout rows, boolean sound, java.util.function.IntConsumer redraw) {
        android.content.SharedPreferences p = prefs();
        if (started && !sound) rows.addView(Look.label(this, "Takes effect the next time the game starts", Look.SMALL, Look.YELLOW));
        if (sound) {
            TextView vt = row(rows, "Volume: " + p.getInt("volume", 2) + " of 10", "The game's sound, from 0 to 10.");
            android.widget.SeekBar vol = new android.widget.SeekBar(this);
            vol.setId(30);
            vol.setMax(10);
            vol.setProgress(p.getInt("volume", 2));
            Look.tint(vol);
            vol.setOnSeekBarChangeListener(new android.widget.SeekBar.OnSeekBarChangeListener() {
                @Override public void onProgressChanged(android.widget.SeekBar s, int v, boolean user) { vt.setText("Volume: " + v + " of 10"); p.edit().putInt("volume", v).apply(); if (started) Native.volume(v); }
                @Override public void onStartTrackingTouch(android.widget.SeekBar s) {}
                @Override public void onStopTrackingTouch(android.widget.SeekBar s) {}
            });
            rows.addView(vol, new android.widget.LinearLayout.LayoutParams(Look.px(460), Look.px(48)));
        } else {
            row(rows, "Internal resolution", "How sharp the 3D is drawn. 1x is the GameCube's own. Higher is sharper, and the phone gets warmer and uses more battery.");
            int now = p.getInt("scale", 2);
            choices(rows, 40, new String[] {"1x (original)", "2x (default)", "3x", "4x"}, now - 1, i -> p.edit().putInt("scale", SCALES[i]).apply(), redraw);
            if (advanced) {
                row(rows, "3D transform and lighting", "Graphics chip: the default, lighter on the processor. Processor: the older path, for comparing a picture problem.");
                choices(rows, 50, new String[] {"Graphics chip", "Processor"}, p.getBoolean("cpu_tl", false) ? 1 : 0, i -> p.edit().putBoolean("cpu_tl", i == 1).apply(), redraw);
            }
        }
    }

    // ---- the in-game menu: Select + Start, Guide or the phone's Back button ----
    private void openMenu() {
        if (menuOpen) return;
        menuOpen = true;
        menuSince = android.os.SystemClock.uptimeMillis();
        section = "Game";
        confirmExit = false;
        keys = 0; sx = sy = cx = cy = lt = rt = hatX = hatY = 0; startSince = startUntil = 0;
        touch.release();
        Native.pad(0, 128, 128, 128, 128, 0, 0);
        Native.pause(true);
        Native.surface(null);   // pause() only stops the sound; without a surface the game waits, its last frame still shown
        showMenu(110);
    }

    private void closeMenu() {
        if (quitting) return;   // the save is being finished: the app closes by itself
        menuOpen = false;
        gameRoot.removeView(menu);
        menu = null;
        keys = 0;
        touch.setVisibility(View.VISIBLE);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        android.view.Surface s = gameView.getHolder().getSurface();
        if (s.isValid()) { Native.surface(s); Native.pause(false); }
    }

    /** Leaves the menu for the start screen; the game stays held in memory. */
    private void exitToStart() {
        menuOpen = false;
        menu = null;
        playing = false;
        touch = null;
        keys = 0;
        startScreen(null);
    }

    /** Builds the menu again over the game, with the focus on the given id. */
    private void showMenu(int focus) {
        Look.scale(this);
        if (menu != null) gameRoot.removeView(menu);
        touch.setVisibility(View.INVISIBLE);
        if (quitting) getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);   // the save is being finished
        else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);   // paused: let the screen turn off
        android.widget.FrameLayout back = new android.widget.FrameLayout(this);
        back.setBackgroundColor(Look.alpha(0x081030, 150));
        back.setClickable(true);   // no touch reaches the controls underneath
        android.widget.LinearLayout line = new android.widget.LinearLayout(this);
        android.widget.FrameLayout front = new android.widget.FrameLayout(this);
        front.addView(line, at(-1, -1, Gravity.TOP, 64, 30, 64, 28));
        back.addView(front);
        avoidCutout(back, front);

        android.widget.LinearLayout left = new android.widget.LinearLayout(this);
        left.setOrientation(android.widget.LinearLayout.VERTICAL);
        int id = 100;
        for (String n : new String[] {"Game", "Display", "Sound", "Controls", "Help"}) {
            int own = id++;
            TextView t = Look.button(this, n, 60, Look.BODY, false, () -> { section = n; confirmExit = false; showMenu(own); });
            t.setId(own);
            Look.paint(t, 60, n.equals(section));
            android.widget.LinearLayout.LayoutParams lp = new android.widget.LinearLayout.LayoutParams(-1, -2);
            lp.bottomMargin = Look.px(10);
            left.addView(t, lp);
        }
        android.widget.ScrollView leftScroll = new android.widget.ScrollView(this);
        leftScroll.addView(left);
        line.addView(leftScroll, new android.widget.LinearLayout.LayoutParams(Look.px(220), -1));

        android.widget.LinearLayout rows = new android.widget.LinearLayout(this);
        rows.setOrientation(android.widget.LinearLayout.VERTICAL);
        android.widget.ScrollView sv = new android.widget.ScrollView(this);
        sv.addView(rows);
        Look.panel(sv);
        android.widget.LinearLayout.LayoutParams panel = new android.widget.LinearLayout.LayoutParams(0, -1, 1);
        panel.leftMargin = Look.px(24);
        line.addView(sv, panel);

        if (quitting) {
            row(rows, "Finishing the save", "The game is writing to its memory card. The app closes when it is done.");
        } else if ("Display".equals(section)) {
            settingRows(rows, false, this::showMenu);
            menuButton(rows, 20, advanced ? "Fewer options" : "More options", () -> { advanced = !advanced; showMenu(20); });
        } else if ("Sound".equals(section)) {
            settingRows(rows, true, this::showMenu);
        } else if ("Controls".equals(section)) {
            row(rows, "Touch stick", "Locked: it stays in one place, bottom left, and never moves while you play. Follow thumb: it starts where your thumb lands.");
            choices(rows, 60, new String[] {"Locked (default)", "Follow thumb"}, touch.locked ? 0 : 1, i -> {
                prefs().edit().putBoolean("stick_locked", i == 0).apply();
                touch.setLocked(i == 0);
            }, this::showMenu);
            row(rows, "Touch controls", "They hide while a gamepad is used; touch the screen to bring them back.");
        } else if ("Help".equals(section)) {
            row(rows, "Touch", "Left side: stick (also the d-pad). Right side: A, B, X, Y. Top: L, R and Z. Bottom: Select and Start.");
            row(rows, "Gamepad", "A, B, X, Y and Start as marked. Z is R1; L and R are the triggers.");
            row(rows, "This menu", "Select + Start together, the Guide button, or the phone's Back button.");
            row(rows, "Saving", "Save in the game's own menus: there are no save states.");
        } else if (confirmExit) {
            row(rows, "Exit game?", "Unsaved progress is lost. Save in the game first.");
            menuButton(rows, 113, "Cancel", () -> { confirmExit = false; showMenu(112); });
            menuButton(rows, 114, "Exit game", this::quitGame);
        } else {
            menuButton(rows, 110, "Resume", this::closeMenu);
            menuButton(rows, 111, "Exit to start screen", this::exitToStart);
            menuButton(rows, 112, "Exit game", () -> { confirmExit = true; showMenu(113); });
        }

        menu = back;
        gameRoot.addView(back);
        back.requestApplyInsets();
        View f = back.findViewById(focus);
        (f != null ? f : back.findViewById(100)).requestFocus();
    }

    private void menuButton(android.widget.LinearLayout rows, int id, String name, Runnable click) {
        TextView b = Look.button(this, name, 60, Look.BODY, false, click);
        b.setId(id);
        android.widget.LinearLayout.LayoutParams lp = new android.widget.LinearLayout.LayoutParams(-1, -2);
        lp.topMargin = Look.px(12);
        rows.addView(b, lp);
    }

    /** A setting's name and its help; returns the name, for a value shown in it. */
    private TextView row(android.widget.LinearLayout rows, String name, String help) {
        TextView n = Look.label(this, name, Look.BODY, Look.WHITE);
        n.setPadding(0, rows.getChildCount() > 0 ? Look.px(26) : 0, 0, Look.px(4));
        rows.addView(n);
        TextView h = Look.label(this, help, Look.SMALL, Look.SOFT);
        h.setPadding(0, 0, 0, Look.px(12));
        rows.addView(h);
        return n;
    }

    /** Side-by-side choices; the chosen one is yellow. Ids from firstId, so the focus comes back after the redraw. */
    private void choices(android.widget.LinearLayout rows, int firstId, String[] names, int current, java.util.function.IntConsumer pick,
                         java.util.function.IntConsumer redraw) {
        android.widget.LinearLayout line = new android.widget.LinearLayout(this);
        for (int i = 0; i < names.length; i++) {
            int n = i;
            TextView b = Look.button(this, names[i], 48, Look.BODY, false, () -> { pick.accept(n); redraw.accept(firstId + n); });
            b.setId(firstId + i);
            Look.paint(b, 48, i == current);
            android.widget.LinearLayout.LayoutParams lp = new android.widget.LinearLayout.LayoutParams(-2, -2);
            lp.rightMargin = Look.px(8);
            line.addView(b, lp);
        }
        rows.addView(line);
    }

    @Override public void onBackPressed() {
        if (playing) {
            if (!menuOpen) openMenu();
            else if (confirmExit) { confirmExit = false; showMenu(112); }
            else closeMenu();
            return;
        }
        if (status == null) { startScreen(null); return; }   // from settings back to the start screen
        super.onBackPressed();
    }

    @Override protected void onActivityResult(int req, int res, android.content.Intent data) {
        super.onActivityResult(req, res, data);
        if (req != PICK || res != RESULT_OK || data == null || data.getData() == null) return;
        startImport(data.getData(), null);
    }

    /** fromPc: the zip the PC launcher copied into the app's folder, deleted once read (imported or not: no retry loop). */
    private void startImport(android.net.Uri uri, File fromPc) {
        if (importing != null || playing || started) return;   // never under a game held in memory
        importing = "Importing...";
        importPart = -1;
        startScreen(null);
        new Thread(() -> {
            String msg;
            try {
                Pack.importFrom(getApplicationContext(), uri, (done, total) -> {
                    String s = total > 0 ? String.format("Importing: %d of %d MB", done >> 20, total >> 20) : String.format("Importing: %d MB", done >> 20);
                    importPart = total > 0 ? Math.min(1f, (float) done / total) : -1;
                    if (!s.equals(importing)) { importing = s; ui(() -> { GameActivity a = self; if (a != null && a.status != null) {
                        a.status.setText(s); if (a.bar != null) { a.bar.part = importPart; a.bar.invalidate(); } } }); }
                });
                msg = fromPc != null ? "Game pack imported from your PC." : "Game pack imported. You can delete the zip from your downloads.";
            } catch (IOException | RuntimeException e) {
                msg = "Not imported: " + e.getMessage();
            }
            if (fromPc != null && !fromPc.delete()) msg += " (its copy could not be deleted)";
            String m = msg;
            // the guard stays on until the screen shows the result: Settings cannot open in between
            ui(() -> { importing = null; GameActivity a = self; if (a != null && !a.isDestroyed() && !playing) a.startScreen(m); });
        }, "import").start();
    }

    /** Starts the game. lib is copied into the app's own folder when it lives in shared storage. */
    private void play(File dir, File iso, File lib, boolean copyLib) {
        playing = true;
        menu = null;
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        android.widget.FrameLayout root = new android.widget.FrameLayout(this);
        SurfaceView v = new SurfaceView(this);
        root.addView(v);
        touch = new TouchPad(this, this);
        touch.setLocked(prefs().getBoolean("stick_locked", true));
        root.addView(touch);
        setContentView(root);
        fullScreen(v);
        gameRoot = root;
        gameView = v;
        if (menuOpen || quitting) showMenu(110);   // a screen made again while the menu was up
        v.getHolder().addCallback(new SurfaceHolder.Callback() {
            @Override public void surfaceCreated(SurfaceHolder sh) {
                if (headlessOn) { Native.headless(false); headlessOn = false; }   // back on screen (or held, under the menu)
                if (started && menuOpen && !quitting) return;   // the game stays held until the menu closes
                Native.surface(sh.getSurface());
                if (!quitting) Native.pause(false);   // finishing a save before quitting: no sound
                else runSince = android.os.SystemClock.uptimeMillis();
                if (started) return;
                started = true;
                main.postDelayed(watch, 200);
                // the game code may not run from shared storage: copy it into the app's own folder
                File local = lib;
                if (copyLib) {
                    local = new File(getFilesDir(), "libgame.so");
                    try { copy(lib, local); } catch (IOException e) { throw new RuntimeException(e); }
                }
                File card = new File(getFilesDir(), "memcard");
                card.mkdirs();
                java.util.ArrayList<String> a = new java.util.ArrayList<>(java.util.Arrays.asList(
                        "--image", iso.getPath(), "--game-lib", local.getPath(), "--card", new File(card, "MemoryCardA.raw").getPath()));
                a.addAll(settingArgs());
                // testing (adb-pushed files only): more arguments, one per line, from args.txt next to game.iso
                if (copyLib) try { for (String line : java.nio.file.Files.readAllLines(new File(dir, "args.txt").toPath())) if (!line.trim().isEmpty()) a.add(line.trim()); }
                catch (IOException e) { /* none */ }
                String[] args = a.toArray(new String[0]);
                String log = new File(dir, "log.txt").getPath();
                new Thread(() -> Native.run(log, args), "dm2gc").start();
            }
            @Override public void surfaceDestroyed(SurfaceHolder sh) {
                noteWrites();
                long now = android.os.SystemClock.uptimeMillis();
                // a save under way (or a quit finishing one): the game runs on with no screen until the card is
                // quiet, so a save is not left half done while the app waits in the background. SaveService,
                // started when the writes began, keeps the app alive if it is swiped away meanwhile.
                // Held by the menu or the start screen, "under way" is judged from when it was held.
                long ref = started && (menuOpen || !playing) ? menuSince : now;
                if ((quitting || ref - writeAt < 3000) && Native.headless(true)) {
                    headlessOn = true; headlessSince = now;
                    // no input while it runs on unseen: let go of everything, as opening the menu does
                    keys = 0; sx = sy = cx = cy = lt = rt = hatX = hatY = 0; startSince = startUntil = 0;
                    if (touch != null) touch.release();
                    Native.pad(0, 128, 128, 128, 128, 0, 0);
                }
                Native.pause(true);
                Native.surface(null);   // returns once the game has let it go
                if (!headlessOn) runSince = -1;   // held: a save being finished waits for the player to come back
            }
            @Override public void surfaceChanged(SurfaceHolder sh, int f, int w, int h) {}
        });
    }

    private static GameActivity self;
    /** Called from native code when the game resets itself: start again in half a second. */
    static void restartLater() {
        GameActivity a = self;
        if (a == null) return;
        android.content.Intent i = new android.content.Intent(a, GameActivity.class);
        android.app.PendingIntent p = android.app.PendingIntent.getActivity(a, 1, i,
                android.app.PendingIntent.FLAG_IMMUTABLE | android.app.PendingIntent.FLAG_CANCEL_CURRENT);
        ((android.app.AlarmManager) a.getSystemService(ALARM_SERVICE)).set(android.app.AlarmManager.RTC, System.currentTimeMillis() + 500, p);
    }

    /** The game runs at 60: on a 90 or 120 Hz screen its frames would land unevenly. */
    private void sixtyHz() {
        android.view.Display d = getWindowManager().getDefaultDisplay();
        android.view.Display.Mode cur = d.getMode();
        for (android.view.Display.Mode m : d.getSupportedModes())
            if (m.getPhysicalWidth() == cur.getPhysicalWidth() && m.getPhysicalHeight() == cur.getPhysicalHeight()
                    && Math.abs(m.getRefreshRate() - 60f) < 1f) {
                WindowManager.LayoutParams lp = getWindow().getAttributes();
                lp.preferredDisplayModeId = m.getModeId();
                getWindow().setAttributes(lp);
            }
    }

    private static void copy(File from, File to) throws IOException {
        if (to.isFile() && to.length() == from.length() && to.lastModified() >= from.lastModified()) return;
        try (InputStream in = new FileInputStream(from); OutputStream out = new FileOutputStream(to)) {
            byte[] buf = new byte[1 << 16];
            for (int n; (n = in.read(buf)) > 0; ) out.write(buf, 0, n);
        }
    }

    private static int bit(int code) {
        switch (code) {
            case KeyEvent.KEYCODE_BUTTON_A: case KeyEvent.KEYCODE_X: return B_A;
            case KeyEvent.KEYCODE_BUTTON_B: case KeyEvent.KEYCODE_Z: return B_B;
            case KeyEvent.KEYCODE_BUTTON_X: case KeyEvent.KEYCODE_C: return B_X;
            case KeyEvent.KEYCODE_BUTTON_Y: case KeyEvent.KEYCODE_V: return B_Y;
            case KeyEvent.KEYCODE_BUTTON_START: case KeyEvent.KEYCODE_ENTER: return B_START;
            case KeyEvent.KEYCODE_BUTTON_SELECT: return B_SELECT;
            case KeyEvent.KEYCODE_BUTTON_R1: case KeyEvent.KEYCODE_E: return B_Z;
            case KeyEvent.KEYCODE_BUTTON_L2: case KeyEvent.KEYCODE_Q: return B_L;
            case KeyEvent.KEYCODE_BUTTON_R2: case KeyEvent.KEYCODE_W: return B_R;
            case KeyEvent.KEYCODE_DPAD_UP: return B_UP;
            case KeyEvent.KEYCODE_DPAD_DOWN: return B_DOWN;
            case KeyEvent.KEYCODE_DPAD_LEFT: return B_LEFT;
            case KeyEvent.KEYCODE_DPAD_RIGHT: return B_RIGHT;
        }
        return 0;
    }

    @Override public boolean dispatchKeyEvent(KeyEvent e) {
        int code = e.getKeyCode();
        boolean down = e.getAction() == KeyEvent.ACTION_DOWN, first = down && e.getRepeatCount() == 0;
        if (playing && code == KeyEvent.KEYCODE_BUTTON_MODE) {
            if (first) { if (menuOpen) closeMenu(); else openMenu(); }
            return true;
        }
        if (!playing || menuOpen) {   // the launcher pages and the menu: the d-pad moves the focus, A presses, B goes back
            if (menuOpen && (code == KeyEvent.KEYCODE_BUTTON_SELECT || code == KeyEvent.KEYCODE_BUTTON_START)) {
                if (first) keys |= bit(code); else if (!down) keys &= ~bit(code);
                if ((keys & (B_SELECT | B_START)) == (B_SELECT | B_START)) closeMenu();
                return true;
            }
            if (e.getKeyCode() == KeyEvent.KEYCODE_BUTTON_A)
                return super.dispatchKeyEvent(new KeyEvent(e.getDownTime(), e.getEventTime(), e.getAction(), KeyEvent.KEYCODE_DPAD_CENTER,
                        e.getRepeatCount(), e.getMetaState(), e.getDeviceId(), e.getScanCode(), e.getFlags(), e.getSource()));
            if (e.getKeyCode() == KeyEvent.KEYCODE_BUTTON_B) {
                // not the release of a B that was held in the game when the menu opened
                if (e.getAction() == KeyEvent.ACTION_UP && (!menuOpen || e.getDownTime() >= menuSince)) onBackPressed();
                return true;
            }
            return super.dispatchKeyEvent(e);
        }
        int b = bit(code);
        if (b == 0) return super.dispatchKeyEvent(e);
        if (first) keys |= b; else if (e.getAction() == KeyEvent.ACTION_UP) keys &= ~b;
        if (touch != null && (e.getSource() & (InputDevice.SOURCE_GAMEPAD | InputDevice.SOURCE_JOYSTICK)) != 0) touch.padUsed();
        send();
        return true;
    }

    @Override public boolean dispatchGenericMotionEvent(MotionEvent e) {
        // on the launcher pages Android turns a hat d-pad and the stick into focus moves itself
        if (!playing || menuOpen || (e.getSource() & InputDevice.SOURCE_JOYSTICK) != InputDevice.SOURCE_JOYSTICK || e.getAction() != MotionEvent.ACTION_MOVE)
            return super.dispatchGenericMotionEvent(e);
        sx = e.getAxisValue(MotionEvent.AXIS_X); sy = e.getAxisValue(MotionEvent.AXIS_Y);
        cx = e.getAxisValue(MotionEvent.AXIS_Z); cy = e.getAxisValue(MotionEvent.AXIS_RZ);
        lt = Math.max(e.getAxisValue(MotionEvent.AXIS_LTRIGGER), e.getAxisValue(MotionEvent.AXIS_BRAKE));
        rt = Math.max(e.getAxisValue(MotionEvent.AXIS_RTRIGGER), e.getAxisValue(MotionEvent.AXIS_GAS));
        hatX = e.getAxisValue(MotionEvent.AXIS_HAT_X); hatY = e.getAxisValue(MotionEvent.AXIS_HAT_Y);
        if (touch != null) touch.padUsed();
        send();
        return true;
    }

    private static int axis(float v) { if (Math.abs(v) < 0.15f) v = 0; return Math.round(128 + v * 100); }

    @Override public void touch(int buttons, float x, float y) { touchButtons = buttons; touchX = x; touchY = y; send(); }

    private void send() {
        if (!playing || menuOpen) return;
        int b = keys | touchButtons;
        if ((b & (B_SELECT | B_START)) == (B_SELECT | B_START)) { openMenu(); return; }
        b &= ~B_SELECT;
        // Start reaches the game 80 ms late, so the Start of Select + Start never does; a shorter tap is sent on release
        long now = android.os.SystemClock.uptimeMillis();
        if ((b & B_START) != 0) {
            if (startSince == 0) { startSince = now; sendLater(); }
            if (now - startSince < 80) b &= ~B_START;
        } else if (startSince != 0) {
            if (now - startSince < 80) { startUntil = now + 80; sendLater(); }
            startSince = 0;
        }
        if (now < startUntil) b |= B_START;
        if (hatX < -0.5f) b |= B_LEFT; if (hatX > 0.5f) b |= B_RIGHT;
        if (hatY < -0.5f) b |= B_UP; if (hatY > 0.5f) b |= B_DOWN;
        if (lt > 0.8f) b |= B_L; if (rt > 0.8f) b |= B_R;
        float ax = Math.abs(touchX) > Math.abs(sx) ? touchX : sx, ay = Math.abs(touchY) > Math.abs(sy) ? touchY : sy;
        int x = axis(ax), y = 256 - axis(ay);
        // the d-pad also moves the stick, as the PC keyboard does (menus read either)
        if ((b & B_LEFT) != 0) x = 28; if ((b & B_RIGHT) != 0) x = 228;
        if ((b & B_UP) != 0) y = 228; if ((b & B_DOWN) != 0) y = 28;
        int l = (b & B_L) != 0 ? 255 : Math.round(lt * 255), r = (b & B_R) != 0 ? 255 : Math.round(rt * 255);
        Native.pad(b, x, y, axis(cx), 256 - axis(cy), l, r);
    }

    private void sendLater() { getWindow().getDecorView().postDelayed(this::send, 80); }
}
