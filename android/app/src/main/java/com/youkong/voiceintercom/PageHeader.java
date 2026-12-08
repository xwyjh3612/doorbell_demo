package com.youkong.voiceintercom;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.os.Build;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.widget.FrameLayout;
import android.widget.ImageButton;
import android.widget.LinearLayout;
import android.widget.TextView;

/** Fixed navigation bar for secondary pages. */
final class PageHeader extends FrameLayout {
    static void addTo(LinearLayout root, String title, boolean light, Runnable back) {
        root.addView(new PageHeader(root.getContext(), title, light, back),
                new LinearLayout.LayoutParams(-1, -2));
    }

    private PageHeader(Context context, String title, boolean light, Runnable back) {
        super(context);
        int ink = light ? 0xff102a37 : 0xffedf3fa;
        setMinimumHeight(dp(56));

        TextView heading = new TextView(context);
        heading.setText(title);
        heading.setTextColor(ink);
        heading.setTextSize(18);
        heading.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        heading.setGravity(Gravity.CENTER);
        heading.setMaxLines(2);
        heading.setEllipsize(TextUtils.TruncateAt.END);
        heading.setPadding(0, dp(7), 0, dp(7));
        if (Build.VERSION.SDK_INT >= 28) heading.setAccessibilityHeading(true);
        LayoutParams titleSlot = new LayoutParams(-1, -2, Gravity.CENTER);
        titleSlot.setMargins(dp(68), 0, dp(68), 0);
        addView(heading, titleSlot);

        ImageButton button = new ImageButton(context);
        button.setImageResource(R.drawable.ic_page_back);
        button.setColorFilter(ink);
        button.setContentDescription("返回上一页");
        button.setScaleType(android.widget.ImageView.ScaleType.CENTER);
        button.setPadding(0, 0, 0, 0);
        button.setStateListAnimator(null);
        GradientDrawable surface = new GradientDrawable();
        surface.setColor(light ? 0xffe3ecef : 0xff182d42);
        surface.setCornerRadius(dp(14));
        button.setBackground(new RippleDrawable(ColorStateList.valueOf(light ? 0x26102a37 : 0x38ffffff), surface, null));
        button.setOnClickListener(v -> back.run());
        LayoutParams buttonSlot = new LayoutParams(dp(48), dp(48), Gravity.START | Gravity.CENTER_VERTICAL);
        buttonSlot.setMarginStart(dp(16));
        addView(button, 0, buttonSlot);

        View rule = new View(context);
        rule.setBackgroundColor(light ? 0xffd9e4e4 : 0xff243749);
        addView(rule, new LayoutParams(-1, dp(1), Gravity.BOTTOM));
    }

    private int dp(int value) { return Math.round(value * getResources().getDisplayMetrics().density); }
}
