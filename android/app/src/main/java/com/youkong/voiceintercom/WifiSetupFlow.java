package com.youkong.voiceintercom;

import android.app.Activity;
import android.content.Context;
import android.content.res.ColorStateList;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.RectF;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.os.Build;
import android.text.InputType;
import android.text.method.HideReturnsTransformationMethod;
import android.text.method.PasswordTransformationMethod;
import android.view.Gravity;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.Button;
import android.widget.EditText;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import java.nio.charset.StandardCharsets;

/** Presentation for the Bluetooth Wi-Fi setup wizard. The Activity owns the BLE connection. */
final class WifiSetupFlow {
    interface Submit { void send(String ssid, String password); }
    enum ConnectionStep { DEVICE, SENDING, ROUTER }
    private static final int INK=0xff102a37, MUTED=0xff4a626c, BG=0xfff3f7f7, LINE=0xffd9e4e4;
    private static final int TEAL=0xff08675f, MINT=0xffe2f2ee, WHITE=Color.WHITE, AMBER=0xff85451b, SAND=0xffffefe2;
    private final Activity activity;
    private final Runnable search, fallback, home;
    private final LinearLayout root, body, steps, footer;
    private final ScrollView scroll;
    private LinearLayout list, actions;
    private TextView empty, scanStatus;
    private Art artwork;
    private Button scanButton;
    private EditText name, password;
    private WifiFormMemory memory;
    private String lastSsid="";
    private boolean showHelp;
    private int step;

    WifiSetupFlow(Activity activity,Runnable search,Runnable fallback,Runnable back,Runnable home) {
        this.activity=activity;this.search=search;this.fallback=fallback;this.home=home;
        activity.getWindow().setStatusBarColor(BG);activity.getWindow().setNavigationBarColor(WHITE);
        activity.getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);
        activity.getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR|View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR);
        root=column();root.setBackgroundColor(BG);
        PageHeader.addTo(root,"设备 Wi-Fi 配网",true,back);
        steps=row();steps.setPadding(dp(20),dp(7),dp(20),dp(10));root.addView(steps);
        scroll=new ScrollView(activity);scroll.setFillViewport(true);scroll.setVerticalScrollBarEnabled(false);
        body=column();body.setPadding(dp(20),dp(8),dp(20),dp(22));body.setFocusableInTouchMode(true);
        scroll.addView(body);root.addView(scroll,new LinearLayout.LayoutParams(-1,0,1));
        footer=column();footer.setPadding(dp(20),dp(10),dp(20),dp(10));footer.setBackgroundColor(WHITE);
        View rule=new View(activity);rule.setBackgroundColor(LINE);root.addView(rule,new LinearLayout.LayoutParams(-1,dp(1)));root.addView(footer);
        if(Build.VERSION.SDK_INT>=35)root.setOnApplyWindowInsetsListener((v,insets)->{
            android.graphics.Insets edges=insets.getInsets(WindowInsets.Type.systemBars()|WindowInsets.Type.displayCutout()|WindowInsets.Type.ime());
            boolean keyboard=insets.isVisible(WindowInsets.Type.ime());
            root.setPadding(edges.left,edges.top,edges.right,edges.bottom);steps.setVisibility(keyboard?View.GONE:View.VISIBLE);
            return insets;
        });
        activity.setContentView(root);
    }

    boolean editing(){return step==2;}
    void wifiPermissionResult(){if(memory!=null)memory.permissionResult();}

    void showSearch() {
        page(1);
        LinearLayout intro=column();intro.setPadding(dp(16),dp(8),dp(16),dp(15));intro.setGravity(Gravity.CENTER_HORIZONTAL);
        GradientDrawable sky=new GradientDrawable(GradientDrawable.Orientation.TL_BR,new int[]{0xffe1f2ed,0xffe7eff5});sky.setCornerRadius(dp(22));intro.setBackground(sky);
        artwork=new Art(activity,0);intro.addView(artwork,new LinearLayout.LayoutParams(-1,dp(112)));
        add(intro,center("找到你的设备",24,INK,true),0);
        add(intro,center("把手机靠近设备，直接用蓝牙搜索。",14,MUTED,false),5);add(body,intro,0);

        LinearLayout region=card();
        LinearLayout caption=row();caption.addView(text("附近设备",16,INK,true),new LinearLayout.LayoutParams(0,-2,1));
        scanStatus=text("等待搜索",12,TEAL,true);caption.addView(scanStatus);add(region,caption,0);
        list=column();add(region,list,0);
        empty=text("找到后，点设备卡片继续。",14,MUTED,false);add(region,empty,7);
        actions=column();add(region,actions,0);region.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        add(body,region,12);
        Button guide=button("找不到设备？  ＋",false);guide.setGravity(Gravity.START|Gravity.CENTER_VERTICAL);
        add(body,guide,8);
        TextView tip=text("首次开机会自动开放配网。重新配网时，待机长按 BOOT 约 6 秒，配网窗口开放约 5 分钟。",14,MUTED,false);
        tip.setPadding(dp(12),0,dp(12),dp(4));tip.setVisibility(showHelp?View.VISIBLE:View.GONE);add(body,tip,3);
        guide.setText(showHelp?"找不到设备？  −":"找不到设备？  ＋");
        guide.setOnClickListener(v->{showHelp=!showHelp;tip.setVisibility(showHelp?View.VISIBLE:View.GONE);guide.setText(showHelp?"找不到设备？  −":"找不到设备？  ＋");});
        scanButton=primary("搜索附近设备",search);
        Button alternative=button("改用设备热点配网",false);alternative.setOnClickListener(v->fallback.run());add(footer,alternative,4);
    }

    void searchState(String title,String message,boolean working,boolean hasDevices) {
        if(step!=1)return;
        scanStatus.setText(hasDevices?"可配网":title);
        empty.setText(message);empty.setVisibility(hasDevices?View.GONE:View.VISIBLE);
        actions.removeAllViews();
        scanButton.setEnabled(!working);scanButton.setAlpha(working?.62f:1f);
        scanButton.setText(working?"正在搜索…":hasDevices?"重新搜索":"搜索附近设备");
        artwork.setScanning(working);
    }

    void optionalAction(String title,Runnable action) {
        if(step!=1)return;
        Button button=button(title,false);button.setOnClickListener(v->action.run());add(actions,button,5);
    }

    void clearDevices(){if(step==1)list.removeAllViews();}

    void device(String suffix,boolean preferred,Runnable choose) {
        if(step!=1)return;
        LinearLayout item=deviceCard(suffix,preferred?"当前对讲设备":"发现于附近",true);
        item.setContentDescription("为语音对讲设备 "+suffix+" 配网");item.setOnClickListener(v->choose.run());add(list,item,8);
    }

    void showForm(String suffix,Submit submit) {
        page(2);
        heading("填写 Wi-Fi 信息","设备使用 2.4 GHz Wi-Fi。");
        add(body,deviceCard(suffix,"本次配置的设备",false),13);
        LinearLayout wireless=card();
        name=field(wireless,"Wi-Fi 名称","输入路由器的 Wi-Fi 名称",false);name.setImeOptions(EditorInfo.IME_ACTION_NEXT);
        password=field(wireless,"Wi-Fi 密码","开放网络可留空",true);
        password.setImeOptions(EditorInfo.IME_ACTION_DONE|EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING);
        memory=new WifiFormMemory(activity,wireless,name,(View)name.getParent(),password,button("读取手机当前 Wi-Fi",false),button("忘记已保存的密码",false),lastSsid,TEAL);
        add(body,wireless,11);
        Runnable send=()->{
            final String ssid=name.getText().toString(), pass=password.getText().toString();
            int s=ssid.getBytes(StandardCharsets.UTF_8).length,p=pass.getBytes(StandardCharsets.UTF_8).length;
            if(s==0||s>32){invalid(name,"请填写 Wi-Fi 名称，最多 32 字节");return;}
            if(p!=0&&(p<8||p>64||(p==64&&!pass.matches("[0-9a-fA-F]{64}")))){invalid(password,"请输入有效的 Wi-Fi 密码");return;}
            lastSsid=ssid;
            memory.submitted(ssid,pass);
            activity.getSystemService(InputMethodManager.class).hideSoftInputFromWindow(password.getWindowToken(),0);
            clearCredentials();submit.send(ssid,pass);
        };
        primary("连接 Wi-Fi",send);
        password.setOnEditorActionListener((v,action,event)->{if(action!=EditorInfo.IME_ACTION_DONE)return false;send.run();return true;});
    }

    void running(String suffix,ConnectionStep step,Runnable cancel) {
        page(3);
        String title, description;
        switch(step){
            case DEVICE: title="正在连接设备…";description="请保持手机靠近设备。";break;
            case SENDING: title="正在发送 Wi-Fi 设置…";description="正在通过蓝牙发送，请保持手机靠近设备。";break;
            default: title="正在连接路由器…";description="设备连上 Wi-Fi 后会自动保存设置。";break;
        }
        outcome(0,title,description,suffix);
        Button stop=button("停止等待",false);stop.setOnClickListener(v->cancel.run());add(footer,stop,0);
    }

    void result(String suffix,String title,String description,boolean success,Runnable edit,Runnable again) {
        page(3);outcome(success?1:2,title,description,suffix);
        primary(success?"返回语音对讲":edit!=null?"修改 Wi-Fi 信息":"重新搜索设备",success?home:edit!=null?edit:again);
        if(!success&&edit!=null){Button searchAgain=button("重新搜索设备",false);searchAgain.setOnClickListener(v->again.run());add(footer,searchAgain,4);}
    }

    void clearCredentials(){
        if(password!=null)password.setText("");
    }

    private void page(int step) {
        this.step=step;clearCredentials();name=password=null;memory=null;
        body.removeAllViews();footer.removeAllViews();steps.removeAllViews();body.requestFocus();scroll.scrollTo(0,0);
        String[] labels={"找设备","填 Wi-Fi","连接结果"};
        for(int i=0;i<labels.length;i++) {
            TextView chip=center((i+1<step?"✓":Integer.toString(i+1))+"  "+labels[i],12,i+1==step?TEAL:MUTED,i+1==step);
            chip.setPadding(dp(2),dp(7),dp(2),dp(7));chip.setBackground(surface(i+1==step?MINT:BG,10,0));
            LinearLayout.LayoutParams p=new LinearLayout.LayoutParams(0,-2,1);if(i>0)p.leftMargin=dp(5);steps.addView(chip,p);
        }
    }

    private void outcome(int mode,String title,String description,String suffix) {
        LinearLayout panel=card();panel.setGravity(Gravity.CENTER_HORIZONTAL);panel.setPadding(dp(18),dp(18),dp(18),dp(23));
        Art art=new Art(activity,mode);panel.addView(art,new LinearLayout.LayoutParams(-1,dp(116)));art.setScanning(mode==0);
        TextView heading=center(title,23,INK,true);if(Build.VERSION.SDK_INT>=28)heading.setAccessibilityHeading(true);add(panel,heading,7);
        add(panel,center(description,14,MUTED,false),8);panel.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);add(body,panel,0);
        if(suffix!=null&&!suffix.isEmpty())add(body,deviceCard(suffix,"本次配置的设备",false),12);
    }

    private void heading(String title,String description) {
        TextView h=text(title,24,INK,true);if(Build.VERSION.SDK_INT>=28)h.setAccessibilityHeading(true);add(body,h,0);
        add(body,text(description,14,MUTED,false),4);
    }

    private LinearLayout deviceCard(String suffix,String subtitle,boolean choice) {
        LinearLayout item=row();item.setPadding(dp(11),dp(10),dp(11),dp(10));item.setMinimumHeight(dp(62));
        item.setBackground(choice?ripple(BG,14,LINE):surface(WHITE,14,LINE));
        ImageView icon=new ImageView(activity);icon.setImageResource(R.drawable.ic_wifi_device);icon.setColorFilter(TEAL);
        icon.setPadding(dp(10),dp(10),dp(10),dp(10));icon.setBackground(surface(MINT,11,0));item.addView(icon,new LinearLayout.LayoutParams(dp(42),dp(42)));
        LinearLayout titles=column();titles.setPadding(dp(11),0,dp(7),0);add(titles,text("语音对讲 · "+suffix,15,INK,true),0);add(titles,text(subtitle,12,MUTED,false),2);
        item.addView(titles,new LinearLayout.LayoutParams(0,-2,1));if(choice)item.addView(text("›",24,TEAL,true));
        item.setFocusable(choice);return item;
    }

    private EditText field(LinearLayout parent,String label,String hint,boolean sensitive) {
        TextView title=text(label,14,INK,true);EditText value=new EditText(activity);value.setId(View.generateViewId());title.setLabelFor(value.getId());
        add(parent,title,parent.getChildCount()==0?0:11);
        LinearLayout box=row();box.setBackground(surface(BG,11,LINE));
        value.setSaveEnabled(false);value.setSingleLine(true);value.setHint(hint);value.setTextColor(INK);value.setHintTextColor(MUTED);
        value.setTextSize(15);value.setPadding(dp(12),dp(8),dp(9),dp(8));value.setMinimumHeight(dp(48));value.setBackgroundColor(Color.TRANSPARENT);
        value.setInputType(InputType.TYPE_CLASS_TEXT|(sensitive?InputType.TYPE_TEXT_VARIATION_PASSWORD:InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS));
        if(Build.VERSION.SDK_INT>=26)value.setImportantForAutofill(View.IMPORTANT_FOR_AUTOFILL_NO);
        if(sensitive)value.setImeOptions(EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING);
        box.addView(value,new LinearLayout.LayoutParams(0,-2,1));
        if(sensitive){Button show=button("显示",false);show.setTextSize(12);show.setMinWidth(dp(62));show.setMinimumWidth(dp(62));
            show.setContentDescription("显示"+label);box.addView(show,new LinearLayout.LayoutParams(dp(65),dp(48)));
            show.setOnClickListener(v->{boolean hidden=value.getTransformationMethod() instanceof PasswordTransformationMethod;
                value.setTransformationMethod(hidden?HideReturnsTransformationMethod.getInstance():PasswordTransformationMethod.getInstance());
                value.setSelection(value.length());show.setText(hidden?"隐藏":"显示");show.setContentDescription((hidden?"隐藏":"显示")+label);
            });}
        add(parent,box,5);return value;
    }

    private void invalid(EditText view,String message){view.requestFocus();view.setError(message);}
    private Button primary(String label,Runnable action){Button b=button(label,true);b.setOnClickListener(v->action.run());add(footer,b,0);return b;}
    private Button button(String label,boolean strong){Button b=new Button(activity);b.setText(label);b.setAllCaps(false);b.setTextSize(15);
        b.setTypeface(Typeface.DEFAULT,Typeface.BOLD);b.setTextColor(strong?WHITE:TEAL);b.setMinHeight(dp(48));b.setMinimumHeight(dp(48));
        b.setPadding(dp(9),0,dp(9),0);b.setStateListAnimator(null);b.setBackground(ripple(strong?TEAL:Color.TRANSPARENT,14,0));return b;}
    private TextView center(String value,int sp,int color,boolean bold){TextView t=text(value,sp,color,bold);t.setGravity(Gravity.CENTER);return t;}
    private TextView text(String value,int sp,int color,boolean bold){TextView t=new TextView(activity);t.setText(value);t.setTextSize(sp);t.setTextColor(color);
        t.setLineSpacing(dp(2),1);if(bold)t.setTypeface(Typeface.DEFAULT,Typeface.BOLD);return t;}
    private LinearLayout column(){LinearLayout l=new LinearLayout(activity);l.setOrientation(LinearLayout.VERTICAL);return l;}
    private LinearLayout row(){LinearLayout l=new LinearLayout(activity);l.setGravity(Gravity.CENTER_VERTICAL);return l;}
    private LinearLayout card(){LinearLayout l=column();l.setPadding(dp(14),dp(13),dp(14),dp(13));l.setBackground(surface(WHITE,16,LINE));return l;}
    private void add(LinearLayout parent,View view,int top){LinearLayout.LayoutParams p=new LinearLayout.LayoutParams(-1,-2);p.topMargin=dp(top);parent.addView(view,p);}
    private GradientDrawable surface(int color,int radius,int line){GradientDrawable d=new GradientDrawable();d.setColor(color);d.setCornerRadius(dp(radius));if(line!=0)d.setStroke(dp(1),line);return d;}
    private RippleDrawable ripple(int color,int radius,int line){return new RippleDrawable(ColorStateList.valueOf(0x25118a7d),surface(color,radius,line),surface(WHITE,radius,0));}
    private int dp(float px){return Math.round(px*activity.getResources().getDisplayMetrics().density);}

    private static final class Art extends View {
        private final Paint paint=new Paint(Paint.ANTI_ALIAS_FLAG);
        private final RectF box=new RectF();
        private final int mode;
        private boolean scanning;
        Art(Context context,int mode){super(context);this.mode=mode;setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);}
        void setScanning(boolean scanning){this.scanning=scanning;invalidate();}
        @Override protected void onDraw(Canvas c){
            super.onDraw(c);c.save();c.translate(getWidth()/2f,getHeight()/2f);float unit=getHeight()/116f;c.scale(unit,unit);
            if(mode!=0){paint.setStyle(Paint.Style.FILL);paint.setColor(mode==1?MINT:SAND);c.drawCircle(0,0,43,paint);
                paint.setColor(mode==1?TEAL:AMBER);paint.setStrokeWidth(4);paint.setStrokeCap(Paint.Cap.ROUND);
                if(mode==1){c.drawLine(-15,0,-4,12,paint);c.drawLine(-4,12,17,-11,paint);}
                else{c.drawLine(0,-14,0,4,paint);c.drawCircle(0,14,2.7f,paint);}c.restore();return;}
            paint.setStyle(Paint.Style.STROKE);paint.setStrokeWidth(1.1f);paint.setColor(0xffa7d4cf);
            c.drawCircle(0,0,52,paint);c.drawCircle(0,0,39,paint);
            if(scanning){float angle=(android.os.SystemClock.uptimeMillis()%2200)/2200f*360;
                box.set(-52,-52,52,52);paint.setStrokeWidth(3);paint.setColor(TEAL);paint.setStrokeCap(Paint.Cap.ROUND);c.drawArc(box,angle,58,false,paint);postInvalidateDelayed(32);}
            paint.setStyle(Paint.Style.FILL);paint.setColor(TEAL);box.set(-23,-29,23,29);c.drawRoundRect(box,12,12,paint);
            paint.setColor(0xff63cabe);c.drawRoundRect(-14,-19,14,-11,4,4,paint);paint.setColor(0xffdaf3ed);c.drawCircle(0,7,8,paint);
            paint.setColor(0xff92d4c9);c.drawCircle(-42,-31,3.1f,paint);c.drawCircle(44,27,3.7f,paint);c.restore();
        }
    }
}
