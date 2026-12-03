package com.kalenjohnson.chronoduo;

import android.app.Activity;
import android.hardware.display.DisplayManager;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Display;
import android.view.ViewGroup;
import android.view.WindowManager;
import android.widget.FrameLayout;

/**
 * Finds a secondary presentation display (e.g. the Ayn Thor's bottom panel)
 * and keeps a SecondScreenPresentation alive on it.
 *
 * Pattern follows zelda3-android / tmc-android / balatro-dualscreen:
 *  - discover by capability (DISPLAY_CATEGORY_PRESENTATION), never by model or
 *    cached display id
 *  - the presentation window must stay non-focusable so controller input keeps
 *    going to the game on the default display
 *  - the system can dismiss a Presentation behind our back (rotation, display
 *    config churn); recover in onDismiss and on display events
 *
 * Sleep/wake note: onResume() fires reliably after every device wake (verified
 * via adb: Cocos2dxActivity logs onPause/onResume around KEYCODE_SLEEP/WAKEUP),
 * so a screen-on BroadcastReceiver is unnecessary for that path -- and was
 * actually harmful here: it was registered in onResume/unregistered in onPause,
 * which guarantees it misses ACTION_SCREEN_ON (that broadcast fires the instant
 * the display powers on, before onResume has run and re-registered it).
 * The real failure mode is different and more subtle: a Presentation created
 * immediately (synchronously) on the first onResume() after wake can end up
 * with isShowing()==true but a permanently black surface -- the display
 * reports ready (DisplayPowerController "Unblocked screen on") before its
 * compositor layer is actually live again. A View.invalidate() cannot recover
 * a dead surface (verified: the panel keeps calling update()/invalidate()
 * every 500ms via its poll loop, yet the screen stays black), only tearing
 * down and recreating the Presentation (a fresh Surface) does. So update()'s
 * post-resume retries must force a real recreate, not just skip out because
 * isShowing() already (falsely) reports true.
 *
 * <p>Dual vs single display: the mode is "does a secondary display exist"
 * ({@link #hasSecondaryDisplay}), NOT "is the Presentation showing" -- the
 * Presentation is dismissed on every onPause and rebuilt after sleep/wake, and
 * the mode must not flap with that. In single mode (or with the {@code
 * single_display} dev override) no Presentation is ever created; instead one
 * overlay-mode {@link PartyPanelView} (gear chip + settings sheet, see {@link
 * PartyPanelView#setOverlayMode}) is added on top of the game's GL view in the
 * activity's content frame, and the mod WebView overlay is hosted there too.
 * Mode changes are reported through {@link ModeListener}.
 */
public final class SecondScreenManager {
    private static final String TAG = "ChronoDuoSS";

    private final Activity activity;
    private final DisplayManager displayManager;
    private final Handler handler = new Handler(Looper.getMainLooper());
    private SecondScreenPresentation presentation;
    private boolean resumed;
    // Set once from AppActivity (a different package -- PartyPanelView.
    // SettingsHost is public for exactly that reason) and re-applied to every
    // panel this manager creates, since a fresh SecondScreenPresentation (and
    // therefore a fresh PartyPanelView) can be built at any time -- system-
    // initiated dismiss/recreate, sleep/wake, display churn -- see show()
    // below and the class doc's recovery notes.
    private PartyPanelView.SettingsHost settingsHost;

    /**
     * Notified with the panel every time {@link #show} builds a fresh
     * {@link SecondScreenPresentation} -- i.e. whenever the panel's own
     * state (whatever AppActivity previously pushed via its {@code setX}
     * methods, like the mods list/catalog) has just been reset to its
     * construction-time defaults. AppActivity uses this to re-push
     * currently-known state so a Presentation torn down and recreated by the
     * system (sleep/wake being the common case -- see the class doc) comes
     * back showing the same thing rather than blank/idle. See {@link
     * #setPanelListener}.
     */
    public interface PanelListener {
        void onPanelAttached(PartyPanelView panel);
    }

    // Mirrors settingsHost above: set once from AppActivity, invoked for
    // every panel this manager creates (not just the first).
    private PanelListener panelListener;

    /** Notified whenever the computed mode (see {@link #hasSecondaryDisplay}) differs from the last one reported. Runs on the main thread. */
    public interface ModeListener {
        void onModeChanged(boolean dualDisplay);
    }

    private ModeListener modeListener;
    // Last mode computed (set at construction, updated in update()).
    private boolean dualDisplay;
    // Dev/test override: pretend no secondary display exists, so single mode
    // can be exercised on a dual-screen device.
    private final boolean forceSingle;

    // Single-display state: the activity's content frame (set by AppActivity),
    // the settings-overlay panel in it, and the mod WebView overlay hosted
    // there. Presentation-hosted equivalents live in SecondScreenPresentation.
    private ViewGroup contentHost;
    private PartyPanelView overlayPanel;
    private ModWebOverlay singleWebOverlay;

    private final DisplayManager.DisplayListener listener = new DisplayManager.DisplayListener() {
        @Override public void onDisplayAdded(int displayId) { update(); }
        @Override public void onDisplayRemoved(int displayId) { update(); }
        @Override public void onDisplayChanged(int displayId) { update(); }
    };

    // Set when the screen actually turned off since our last resume; gates the
    // forced recreate so healthy resumes (app switches, overlays) don't flash.
    private boolean screenWasOff;
    private final android.content.BroadcastReceiver screenOffReceiver =
            new android.content.BroadcastReceiver() {
                @Override public void onReceive(android.content.Context c, android.content.Intent i) {
                    screenWasOff = true;
                }
            };

    public SecondScreenManager(Activity activity, boolean forceSingle) {
        this.activity = activity;
        this.forceSingle = forceSingle;
        this.displayManager = (DisplayManager) activity.getSystemService(Activity.DISPLAY_SERVICE);
        // First evaluation, synchronous, so the caller can apply the mode
        // before the first frame (no listener is registered yet to fire).
        this.dualDisplay = hasSecondaryDisplay();
        // Registered for the manager's whole life (not resume/pause) so it
        // can't miss the broadcast — SCREEN_ON/OFF fire before onResume runs.
        activity.registerReceiver(screenOffReceiver,
                new android.content.IntentFilter(android.content.Intent.ACTION_SCREEN_OFF));
    }

    /**
     * The current presentation's live panel view, or null when no
     * presentation is showing (or its own view isn't created yet) -- see
     * {@link SecondScreenPresentation#getPanel()}. Null-safe at both hops so
     * callers never need to check {@code isShowing()} themselves.
     */
    public PartyPanelView getPanel() {
        if (overlayPanel != null) return overlayPanel;
        return presentation != null ? presentation.getPanel() : null;
    }

    /** True when a secondary presentation display exists (and the single-display override is off). Evaluated live, independent of whether the Presentation is currently showing. */
    public boolean hasSecondaryDisplay() {
        return !forceSingle && findSecondaryDisplay() != null;
    }

    /** Sets (or clears) the listener for dual/single mode changes -- see {@link ModeListener}. Does not fire immediately; read {@link #hasSecondaryDisplay} for the initial mode. */
    public void setModeListener(ModeListener l) {
        modeListener = l;
    }

    /** The activity content frame the single-display overlays are added to (AppActivity passes Cocos2dxActivity's frame layout). Must be set before {@link #onResume}. */
    public void setContentHost(ViewGroup host) {
        contentHost = host;
    }

    /**
     * Opens the mod WebView overlay on whichever host is active: the
     * Presentation (dual) or the activity content frame (single).
     * @return false when neither is available (e.g. Presentation not up yet).
     */
    public boolean openModWebView(String url, ModWebOverlay.Host host) {
        if (presentation != null) {
            presentation.openModWebView(url, host);
            return true;
        }
        if (!dualDisplay && contentHost instanceof FrameLayout) {
            if (singleWebOverlay == null) {
                // The activity window is focusable already: no focus hook.
                singleWebOverlay = new ModWebOverlay(activity, (FrameLayout) contentHost, null);
            }
            singleWebOverlay.open(url, host);
            // Built lazily above the panel, but a panel re-added later would
            // be on top of it -- keep the web page above the settings sheet.
            singleWebOverlay.bringToFront();
            return true;
        }
        return false;
    }

    /** Updates the mod WebView overlay's status text on whichever host(s) have one. */
    public void setWebViewStatus(String text) {
        if (presentation != null) presentation.setWebViewStatus(text);
        if (singleWebOverlay != null) singleWebOverlay.setStatus(text);
    }

    /** Closes the mod WebView overlay on whichever host(s) have one. */
    public void closeModWebView() {
        if (presentation != null) presentation.closeModWebView();
        if (singleWebOverlay != null) singleWebOverlay.close();
    }

    /**
     * The current presentation itself, or null when none is showing -- lets
     * {@code AppActivity} reach {@link SecondScreenPresentation#openModWebView}/
     * {@code closeModWebView} for the Nexus-page mod-get flow (see {@code
     * PartyPanelView.SettingsHost#requestModGet}), which needs the
     * Presentation (for its window/focus), not just its panel view.
     */
    public SecondScreenPresentation getPresentation() {
        return presentation;
    }

    /**
     * Sets (or clears, with null) the host wired onto every panel this
     * manager creates -- see {@link PartyPanelView.SettingsHost} and the
     * {@link #settingsHost} field doc. Applied immediately to the current
     * panel too, if one is showing.
     */
    public void setSettingsHost(PartyPanelView.SettingsHost host) {
        settingsHost = host;
        PartyPanelView panel = getPanel();
        if (panel != null) panel.setSettingsHost(host);
    }

    /**
     * Sets (or clears, with null) the listener notified whenever a fresh
     * panel is created -- see {@link PanelListener}. Does NOT fire
     * immediately for an already-showing panel (unlike {@link
     * #setSettingsHost}): this is called once from {@code AppActivity#onCreate}
     * before the first panel ever exists (the first {@link #show} happens
     * later, from {@link #onResume}), so there is nothing to catch up on at
     * registration time.
     */
    public void setPanelListener(PanelListener listener) {
        panelListener = listener;
    }

    public void onDestroy() {
        removeOverlayPanel();
        if (singleWebOverlay != null) {
            singleWebOverlay.destroy();
            singleWebOverlay = null;
        }
        try {
            activity.unregisterReceiver(screenOffReceiver);
        } catch (IllegalArgumentException ignored) {
        }
    }

    public void onResume() {
        resumed = true;
        displayManager.registerDisplayListener(listener, handler);
        update();
        if (screenWasOff) {
            screenWasOff = false;
            // After a genuine wake, the presentation created just above can sit
            // on a dead compositor surface while claiming isShowing() (see
            // class doc); one forced recreate shortly after revives it.
            handler.postDelayed(this::forceUpdate, 700);
        }
    }

    public void onPause() {
        resumed = false;
        displayManager.unregisterDisplayListener(listener);
        dismiss();
    }

    private void update() {
        if (!resumed) return;
        Display target = forceSingle ? null : findSecondaryDisplay();
        boolean dual = target != null;
        if (dual) removeOverlayPanel(); else addOverlayPanel();
        if (dual != dualDisplay) {
            dualDisplay = dual;
            Log.i(TAG, "display mode -> " + (dual ? "dual" : "single"));
            if (modeListener != null) modeListener.onModeChanged(dual);
        }
        if (!dual) {
            dismiss();
            return;
        }
        if (presentation != null) {
            if (presentation.getDisplay().getDisplayId() == target.getDisplayId()
                    && presentation.isShowing()) {
                return;
            }
            dismiss();
        }
        show(target);
    }

    /** Unconditionally tears down and recreates the presentation, if a target
     *  display is available. Unlike update(), this ignores isShowing() -- see
     *  class doc for why that check alone can't detect a dead-but-"showing"
     *  surface after a sleep/wake cycle. */
    private void forceUpdate() {
        if (!resumed) return;
        dismiss();
        update();
    }

    /** Single mode: puts one overlay-mode panel on top of the game's GL view. Idempotent. */
    private void addOverlayPanel() {
        if (overlayPanel != null || contentHost == null) return;
        PartyPanelView panel = new PartyPanelView(activity);
        panel.setOverlayMode(true);
        contentHost.addView(panel, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        overlayPanel = panel;
        if (singleWebOverlay != null) singleWebOverlay.bringToFront();
        if (settingsHost != null) panel.setSettingsHost(settingsHost);
        if (panelListener != null) panelListener.onPanelAttached(panel);
        Log.i(TAG, "single-display settings overlay attached");
    }

    /** Dual mode / teardown: removes the overlay panel (and the single-mode web overlay with it). Idempotent. */
    private void removeOverlayPanel() {
        if (overlayPanel != null) {
            if (contentHost != null) contentHost.removeView(overlayPanel);
            overlayPanel = null;
        }
        if (singleWebOverlay != null) {
            singleWebOverlay.destroy();
            singleWebOverlay = null;
        }
    }

    private Display findSecondaryDisplay() {
        int gameDisplayId = activity.getWindowManager().getDefaultDisplay().getDisplayId();
        for (Display d : displayManager.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION)) {
            if (d.getDisplayId() != gameDisplayId && d.getDisplayId() != Display.DEFAULT_DISPLAY) {
                return d;
            }
        }
        return null;
    }

    private void show(Display display) {
        SecondScreenPresentation p = new SecondScreenPresentation(activity, display);
        p.setOnDismissListener(dialog -> {
            if (presentation == dialog) {
                presentation = null;
                // system-initiated dismiss; try to come back
                handler.postDelayed(this::update, 250);
            }
        });
        try {
            p.show();
            presentation = p;
            PartyPanelView panel = p.getPanel();
            if (panel != null) {
                if (settingsHost != null) panel.setSettingsHost(settingsHost);
                if (panelListener != null) panelListener.onPanelAttached(panel);
            }
            Log.i(TAG, "presentation shown on display " + display.getDisplayId());
        } catch (WindowManager.InvalidDisplayException | SecurityException e) {
            Log.w(TAG, "cannot show presentation on display " + display.getDisplayId(), e);
        }
    }

    private void dismiss() {
        if (presentation != null) {
            SecondScreenPresentation p = presentation;
            presentation = null;
            p.setOnDismissListener(null);
            p.dismiss();
        }
    }
}
