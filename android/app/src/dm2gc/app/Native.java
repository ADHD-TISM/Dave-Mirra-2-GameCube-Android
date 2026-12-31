package dm2gc.app;

final class Native {
    static { System.loadLibrary("dm2gc"); }
    /** Runs the game (args as on the PC); the process ends with it. */
    static native int run(String log, String[] args);
    /** A new surface, or null: the surface is going (returns once the game has let it go). */
    static native void surface(android.view.Surface s);
    /** The app goes to the background (true) or is back (false). */
    static native void pause(boolean on);
    /** The game's volume, 0-10, applied at once. */
    static native void volume(int v);
    /** Memory card writes so far (it rises while the game saves). */
    static native int cardWrites();
    /** With no surface, run the game on (true: a save is being finished) or hold it (false, the default).
     *  Returns whether it runs on (false when the phone's graphics offer no off-screen surface). */
    static native boolean headless(boolean on);
    /** Pad 1: GameCube buttons (Pad.B_*), sticks 0-255 centred on 128, triggers 0-255. */
    static native void pad(int buttons, int sx, int sy, int cx, int cy, int l, int r);
    /** Ends the game's process at once. */
    static native void quit();
    private Native() {}
}
