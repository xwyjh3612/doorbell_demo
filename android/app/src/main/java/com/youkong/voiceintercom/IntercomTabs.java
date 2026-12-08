package com.youkong.voiceintercom;

import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.view.Gravity;
import android.view.View;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;

final class IntercomTabs extends LinearLayout {
    private final LinearLayout[] targets=new LinearLayout[3];
    private final ImageView[] icons=new ImageView[3];
    private final TextView[] captions=new TextView[3];
    IntercomTabs(Context context,java.util.function.IntConsumer select) {
        super(context);setOrientation(VERTICAL);setBackgroundColor(0xff0d1d2f);
        View border=new View(context);border.setBackgroundColor(0xff263d50);addView(border,new LayoutParams(-1,dp(1)));
        LinearLayout row=new LinearLayout(context);row.setPadding(dp(23),dp(4),dp(23),dp(4));addView(row,new LayoutParams(-1,-2));
        tab(row,0,"首页",R.drawable.ic_home_nav,()->select.accept(0));
        tab(row,1,"记录",R.drawable.ic_records_nav,()->select.accept(1));
        tab(row,2,"我的",R.drawable.ic_profile_nav,()->select.accept(2));
        active(0);
    }
    void active(int current){for(int i=0;i<targets.length;i++){
        boolean chosen=i==current; int tone=chosen?0xff77ebd4:0xff99b0c2;
        targets[i].setSelected(chosen);icons[i].setColorFilter(tone);
        icons[i].setBackground(shape(chosen?0xff1c4049:0,16));captions[i].setTextColor(tone);
        captions[i].setTypeface(Typeface.DEFAULT,chosen?Typeface.BOLD:Typeface.NORMAL);
    }}
    private void tab(LinearLayout row,int index,String label,int icon,Runnable action){
        Context context=getContext();LinearLayout item=new LinearLayout(context);item.setOrientation(VERTICAL);item.setGravity(Gravity.CENTER);
        targets[index]=item;item.setFocusable(true);item.setContentDescription(label);item.setMinimumHeight(dp(52));
        item.setOnClickListener(v->action.run());item.setBackground(new RippleDrawable(ColorStateList.valueOf(0x2843e2c7),null,shape(0xffffffff,15)));
        ImageView glyph=new ImageView(context);icons[index]=glyph;glyph.setImageResource(icon);
        glyph.setPadding(dp(17),dp(3),dp(17),dp(3));
        glyph.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);item.addView(glyph,new LayoutParams(dp(57),dp(27)));
        TextView text=new TextView(context);captions[index]=text;text.setText(label);text.setTextSize(12);text.setGravity(Gravity.CENTER);
        text.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);item.addView(text);
        row.addView(item,new LayoutParams(0,-2,1));
    }
    private GradientDrawable shape(int color,int radius){GradientDrawable g=new GradientDrawable();g.setColor(color);g.setCornerRadius(dp(radius));return g;}
    private int dp(int n){return Math.round(n*getResources().getDisplayMetrics().density);}
}
