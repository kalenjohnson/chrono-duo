package com.kalenjohnson.chronoduo;

import android.content.Context;
import android.graphics.Color;
import android.view.Gravity;
import android.view.View;
import android.webkit.CookieManager;
import android.webkit.WebChromeClient;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

/**
 * The mod-page in-app WebView overlay (see {@code PartyPanelView.SettingsHost
 * #requestModGet} / {@code AppActivity#openModWebView}), extracted from
 * {@link SecondScreenPresentation} so the same overlay can sit in either host:
 * the Presentation's root frame (dual-display) or the activity's content frame
 * (single-display, see {@link SecondScreenManager}).
 *
 * <p>Lazily built on first {@link #open}; {@link #destroy} tears the WebView
 * down (a Surface holder) and leaves the instance reusable. The host supplies
 * a {@link FocusHook}: the Presentation's window is non-focusable by default
 * and must be made focusable while the overlay is open so the page can take
 * typed input (a Nexus login); the activity window needs nothing.
 */
public final class ModWebOverlay {
    /** Callback for {@link #open}: {@code onDownloadStart} fires once per WebView-initiated download (see {@link android.webkit.DownloadListener}); {@code onClosed} fires when the overlay is dismissed (Close button or {@link #close}), whichever comes first. */
    public interface Host {
        void onDownloadStart(String url, String userAgent, String contentDisposition,
                              String mimeType, long contentLength, String cookie);
        void onClosed();
    }

    /** Lets the host window gain focus while the overlay is open ({@code true}) and drop it again on close/destroy ({@code false}). */
    public interface FocusHook {
        void setFocusable(boolean focusable);
    }

    private final Context ctx;
    private final FrameLayout parent;
    private final FocusHook focusHook;

    private LinearLayout webOverlay;
    private WebView webView;
    private TextView webTitle;
    private Host webHost;

    public ModWebOverlay(Context ctx, FrameLayout parent, FocusHook focusHook) {
        this.ctx = ctx;
        this.parent = parent;
        this.focusHook = focusHook;
    }

    /**
     * Opens {@code url} full-screen over {@code parent}, in a WebView with
     * JavaScript + DOM storage enabled and cookies persisted across launches
     * (the {@link CookieManager} default) -- needed for a Nexus Mods login.
     * A top bar shows the page title and a Close button. {@code host} is told
     * about every download the page starts and about the close.
     */
    public void open(String url, Host host) {
        webHost = host;
        if (webOverlay == null) buildWebOverlay();
        webOverlay.setVisibility(View.VISIBLE);
        if (focusHook != null) focusHook.setFocusable(true);
        webView.requestFocus();
        webView.loadUrl(url);
    }

    /** Updates the top-bar title/status text without navigating the page. No-op if the overlay isn't built. */
    public void setStatus(String text) {
        if (webTitle != null) webTitle.setText(text);
    }

    /** Re-stacks the overlay above everything else in {@code parent} (no-op if not built). */
    public void bringToFront() {
        if (webOverlay != null) webOverlay.bringToFront();
    }

    /** Closes the overlay (if open), drops focusability, and fires {@link Host#onClosed} exactly once. Safe to call when already closed. */
    public void close() {
        boolean wasOpen = webOverlay != null && webOverlay.getVisibility() == View.VISIBLE;
        if (webOverlay != null) webOverlay.setVisibility(View.GONE);
        if (webView != null) webView.loadUrl("about:blank");
        if (focusHook != null) focusHook.setFocusable(false);
        Host h = webHost;
        webHost = null;
        if (wasOpen && h != null) h.onClosed();
    }

    /** Drops focusability, destroys the WebView and removes the overlay from {@code parent} without firing {@link Host#onClosed}. A later {@link #open} rebuilds it. */
    public void destroy() {
        if (focusHook != null) focusHook.setFocusable(false);
        if (webView != null) {
            webView.destroy();
            webView = null;
        }
        if (webOverlay != null) {
            parent.removeView(webOverlay);
        }
        webOverlay = null;
        webTitle = null;
        webHost = null;
    }

    private void buildWebOverlay() {
        webView = new WebView(ctx);
        WebSettings s = webView.getSettings();
        s.setJavaScriptEnabled(true);
        s.setDomStorageEnabled(true);
        CookieManager.getInstance().setAcceptCookie(true);
        CookieManager.getInstance().setAcceptThirdPartyCookies(webView, true);
        webView.setWebViewClient(new WebViewClient()); // keep navigation inside this WebView, not a system browser
        webView.setWebChromeClient(new WebChromeClient() {
            @Override public void onReceivedTitle(WebView view, String title) {
                if (webTitle != null && title != null) webTitle.setText(title);
            }
        });
        webView.setDownloadListener((url, userAgent, contentDisposition, mimeType, contentLength) -> {
            String cookie = CookieManager.getInstance().getCookie(url);
            if (webHost != null) {
                webHost.onDownloadStart(url, userAgent, contentDisposition, mimeType, contentLength, cookie);
            }
        });

        Button close = new Button(ctx);
        close.setText("Close");
        close.setOnClickListener(v -> close());

        webTitle = new TextView(ctx);
        webTitle.setTextColor(Color.WHITE);
        webTitle.setGravity(Gravity.CENTER_VERTICAL);
        webTitle.setSingleLine(true);
        int pad = (int) (8 * ctx.getResources().getDisplayMetrics().density);
        webTitle.setPadding(pad, 0, pad, 0);

        LinearLayout bar = new LinearLayout(ctx);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setBackgroundColor(Color.BLACK);
        bar.setPadding(pad, pad, pad, pad);
        bar.addView(close, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        LinearLayout.LayoutParams titleLp = new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f);
        bar.addView(webTitle, titleLp);

        webOverlay = new LinearLayout(ctx);
        webOverlay.setOrientation(LinearLayout.VERTICAL);
        webOverlay.setBackgroundColor(Color.BLACK);
        // Swallow stray taps on the bar so they never reach the game/panel
        // beneath (matters in single-display mode, where the game's GL view
        // is under this overlay).
        webOverlay.setClickable(true);
        webOverlay.addView(bar, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));
        webOverlay.addView(webView, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));
        webOverlay.setVisibility(View.GONE);
        parent.addView(webOverlay, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
    }
}
