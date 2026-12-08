package com.youkong.voiceintercom;

import android.Manifest;
import android.app.Activity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.content.res.ColorStateList;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.PowerManager;
import android.provider.Settings;
import android.text.InputType;
import android.view.Gravity;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.*;
import java.net.URI;

public final class DeviceWorkspaceActivity extends Activity {
    static final String PAGE="page", SETTINGS="settings", PERMISSIONS="permissions", DEVICE="device";
    private static final int NIGHT=0xff081323, PANEL=0xff112237, SURFACE=0xff182f44, LINE=0xff284154;
    private static final int INK=0xffe8f2fa, DIM=0xff9eb4c5, TEAL=0xff65e2c9, AMBER=0xffffc179;
    private static final String DEFAULT_DEVICE="189833342344184", DEFAULT_SERVER="https://voice.2811.top", DEFAULT_GROUP="web_client_001";
    private LinearLayout body, footer, permissionRows;
    private TextView permissionSummary;
    private SharedPreferences prefs;
    private String page;

    @Override public void onCreate(Bundle state){
        super.onCreate(state);prefs=getSharedPreferences("intercom",MODE_PRIVATE);page=getIntent().getStringExtra(PAGE);
        getWindow().setStatusBarColor(NIGHT);getWindow().setNavigationBarColor(NIGHT);
        getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);
        LinearLayout root=column();root.setBackgroundColor(NIGHT);
        String label=DEVICE.equals(page)?"添加设备":PERMISSIONS.equals(page)?"权限检测":"连接设置";
        PageHeader.addTo(root,label,false,this::finish);
        ScrollView scroll=new ScrollView(this);scroll.setFillViewport(true);scroll.setVerticalScrollBarEnabled(false);
        body=column();body.setFocusableInTouchMode(true);body.setPadding(dp(20),dp(12),dp(20),dp(22));scroll.addView(body);
        root.addView(scroll,new LinearLayout.LayoutParams(-1,0,1));
        footer=column();footer.setPadding(dp(20),dp(10),dp(20),dp(12));footer.setBackgroundColor(0xff0d1d2f);footer.setVisibility(View.GONE);root.addView(footer);
        if(Build.VERSION.SDK_INT>=35)root.setOnApplyWindowInsetsListener((v,insets)->{
            android.graphics.Insets bars=insets.getInsets(WindowInsets.Type.systemBars()|WindowInsets.Type.displayCutout()|WindowInsets.Type.ime());
            root.setPadding(bars.left,bars.top,bars.right,bars.bottom);return insets;
        });
        setContentView(root);
        if(DEVICE.equals(page))devicePage();else if(PERMISSIONS.equals(page))permissionsPage();else settingsPage();
        body.requestFocus();
    }

    @Override protected void onResume(){super.onResume();if(permissionRows!=null)refreshPermissions();}

    private void settingsPage(){
        LinearLayout handset=card();add(handset,text("本机",14,TEAL,true),0);
        EditText name=field(handset,"本机名称",CallService.phoneName(prefs),InputType.TYPE_CLASS_TEXT);
        EditText group=field(handset,"接听组 ID",prefs.getString("local",DEFAULT_GROUP),InputType.TYPE_CLASS_TEXT|InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        add(handset,text("同组手机使用相同的接听组 ID。",12,DIM,false),7);add(body,handset,2);
        LinearLayout connection=card();add(connection,text("服务器",14,TEAL,true),0);
        EditText address=field(connection,"服务地址",prefs.getString("server",DEFAULT_SERVER),InputType.TYPE_CLASS_TEXT|InputType.TYPE_TEXT_VARIATION_URI);
        add(body,connection,10);
        secondary(body,"修改设备服务器", "通过蓝牙配置设备端的服务地址",()->startActivity(new Intent(this,NearbyProvisionActivity.class)),10);
        action("保存并连接",()->{
            String n=name.getText().toString().trim(),g=group.getText().toString().trim(),a=address.getText().toString().trim().replaceAll("/+$", "");
            if(n.isEmpty()||n.length()>40||n.matches("(?s).*\\p{Cntrl}.*")){error(name,"请输入 1–40 个字符的本机名称");return;}
            if(!validId(g)){error(group,"请输入有效的接听组 ID");return;}
            try {
                URI uri=URI.create(a);
                if(!"https".equals(uri.getScheme())||uri.getHost()==null||uri.getUserInfo()!=null||uri.getQuery()!=null||uri.getFragment()!=null||!uri.getPath().isEmpty())throw new IllegalArgumentException();
            }catch(IllegalArgumentException invalid){error(address,"请输入 HTTPS 服务地址，如 https://voice.2811.top");return;}
            prefs.edit().putString("phone_name",n).putString("local",g).putString("server",a).apply();saved();
        });
    }

    private void devicePage(){
        LinearLayout form=card();add(form,text("按设备编号添加",17,INK,true),0);
        EditText input=field(form,"设备编号","",InputType.TYPE_CLASS_TEXT|InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS);
        input.setHint("输入设备上的完整编号");add(form,text("当前设备 · "+prefs.getString("device",DEFAULT_DEVICE),12,DIM,false),8);add(body,form,2);
        secondary(body,"从语音对讲平台选择","登录后查看项目和已绑定的设备",()->startActivityForResult(new Intent(this,PlatformActivity.class),90),10);
        action("添加并使用",()->{
            String value=input.getText().toString().trim();
            if(!validId(value)){error(input,"输入完整设备编号，仅支持字母、数字、下划线和短横线");return;}
            prefs.edit().putString("device",value).apply();saved();
        });
    }

    @Override protected void onActivityResult(int request,int result,Intent data){super.onActivityResult(request,result,data);if(request==90&&result==RESULT_OK)saved();}
    private void saved(){setResult(RESULT_OK);finish();}
    private boolean validId(String value){return value.matches("[A-Za-z0-9_-]{1,63}");}

    private void permissionsPage(){
        LinearLayout summary=card();summary.setBackground(shape(SURFACE,17,LINE));
        permissionSummary=text("正在检查…",16,TEAL,true);permissionSummary.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        add(summary,permissionSummary,0);add(body,summary,2);
        permissionRows=column();add(body,permissionRows,5);
        TextView extra=text("若权限已开启仍收不到来电，可在系统中检查自启动和后台运行设置。",12,DIM,false);add(body,extra,12);
    }

    private void refreshPermissions(){
        NotificationManager nm=getSystemService(NotificationManager.class);
        NotificationChannel ch=Build.VERSION.SDK_INT>=26?nm.getNotificationChannel(CallService.CALL_CHANNEL):null;
        boolean notify=nm.areNotificationsEnabled();
        boolean notifyOk=notify&&(Build.VERSION.SDK_INT<26||ch==null||ch.getImportance()>=NotificationManager.IMPORTANCE_HIGH);
        boolean full=Build.VERSION.SDK_INT<34||nm.canUseFullScreenIntent(),overlay=Settings.canDrawOverlays(this);
        boolean mic=checkSelfPermission(Manifest.permission.RECORD_AUDIO)==PackageManager.PERMISSION_GRANTED;
        boolean battery=getSystemService(PowerManager.class).isIgnoringBatteryOptimizations(getPackageName());
        int lock=-1;
        try{lock=Settings.Secure.getInt(getContentResolver(),"lock_screen_show_notifications",-1);}catch(SecurityException ignored){ }
        if(Build.VERSION.SDK_INT>=26&&ch!=null&&ch.getLockscreenVisibility()==Notification.VISIBILITY_SECRET)lock=0;
        int missing=(notifyOk?0:1)+(full?0:1)+(overlay?0:1)+(mic?0:1)+(lock==0?1:0);
        permissionSummary.setText(missing==0?"可检测的来电权限已就绪":"有 "+missing+" 项需要设置");permissionSummary.setTextColor(missing==0?TEAL:AMBER);
        permissionRows.removeAllViews();
        check("来电通知",notifyOk?"已开启":notify?"提醒级别过低":"未开启",notifyOk,"显示来电通知和接听按钮",()->{
            if(Build.VERSION.SDK_INT>=26){Intent target=new Intent(notify&&ch!=null?Settings.ACTION_CHANNEL_NOTIFICATION_SETTINGS:Settings.ACTION_APP_NOTIFICATION_SETTINGS)
                    .putExtra(Settings.EXTRA_APP_PACKAGE,getPackageName()).putExtra(Settings.EXTRA_CHANNEL_ID,CallService.CALL_CHANNEL);system(target);}
            else system(appSettings());
        });
        check("锁屏全屏来电",Build.VERSION.SDK_INT<34?"无需单独开启":full?"已开启":"未开启",full,"锁屏时显示来电界面",
                Build.VERSION.SDK_INT>=34?()->system(new Intent(Settings.ACTION_MANAGE_APP_USE_FULL_SCREEN_INTENT,appUri())):null);
        check("后台弹窗",overlay?"已开启":"未开启",overlay,"切换到其他应用时提醒来电",()->system(new Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION,appUri())));
        check("麦克风",mic?"已允许":"未允许",mic,"通话时采集手机声音",()->{if(!mic&&shouldShowRequestPermissionRationale(Manifest.permission.RECORD_AUDIO))
            requestPermissions(new String[]{Manifest.permission.RECORD_AUDIO},21);else system(appSettings());});
        check("锁屏通知",lock==1?"已开启":lock==0?"已关闭":"需在系统确认",lock!=0,"控制锁屏上是否显示通知",()->system(new Intent("android.settings.NOTIFICATION_SETTINGS")));
        check("电池优化",battery?"已放行":"由系统管理",true,"后台接听不稳定时，可检查后台运行限制",()->system(new Intent(Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS)));
    }
    @Override public void onRequestPermissionsResult(int request,String[] names,int[] states){super.onRequestPermissionsResult(request,names,states);if(request==21&&permissionRows!=null)refreshPermissions();}

    private void check(String title,String status,boolean ready,String note,Runnable open){
        LinearLayout block=card();LinearLayout top=row();TextView name=text(title,15,INK,true);top.addView(name,new LinearLayout.LayoutParams(0,-2,1));
        TextView badge=text(status,12,ready?TEAL:AMBER,true);badge.setPadding(dp(7),dp(5),dp(7),dp(5));badge.setBackground(shape(ready?0xff1c4148:0xff49372c,9,0));top.addView(badge);
        if(open!=null){TextView arrow=text(" ›",22,TEAL,false);top.addView(arrow);block.setFocusable(true);block.setOnClickListener(v->open.run());block.setBackground(ripple(PANEL,14,LINE));}
        add(block,top,0);add(block,text(note,12,DIM,false),5);add(permissionRows,block,8);
    }

    private Uri appUri(){return Uri.parse("package:"+getPackageName());}
    private Intent appSettings(){return new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS,appUri());}
    private void system(Intent intent){try{startActivity(intent);}catch(android.content.ActivityNotFoundException|SecurityException e){
        try{startActivity(appSettings());}catch(android.content.ActivityNotFoundException|SecurityException ignored){Toast.makeText(this,"请从手机系统设置手动调整",Toast.LENGTH_SHORT).show();}
    }}
    private void error(EditText edit,String text){edit.requestFocus();TextView note=(TextView)edit.getTag();note.setText(text);note.setVisibility(View.VISIBLE);}
    private EditText field(LinearLayout parent,String label,String value,int type){
        EditText input=new EditText(this);input.setId(View.generateViewId());TextView text=text(label,13,DIM,true);text.setLabelFor(input.getId());add(parent,text,10);
        input.setInputType(type);input.setSingleLine(true);input.setText(value);input.setTextSize(15);input.setTextColor(INK);input.setHintTextColor(DIM);
        input.setMinimumHeight(dp(48));input.setPadding(dp(11),dp(7),dp(11),dp(7));input.setBackground(shape(NIGHT,10,LINE));add(parent,input,4);
        TextView note=text("",12,AMBER,false);note.setVisibility(View.GONE);note.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        add(parent,note,5);input.setTag(note);
        input.addTextChangedListener(new android.text.TextWatcher(){
            @Override public void beforeTextChanged(CharSequence text,int start,int count,int after){}
            @Override public void onTextChanged(CharSequence text,int start,int before,int count){note.setVisibility(View.GONE);}
            @Override public void afterTextChanged(android.text.Editable text){}
        });return input;
    }
    private void secondary(LinearLayout parent,String label,String hint,Runnable perform,int gap){
        LinearLayout entry=row();entry.setPadding(dp(13),dp(10),dp(13),dp(10));entry.setMinimumHeight(dp(54));entry.setBackground(ripple(PANEL,14,LINE));
        LinearLayout labels=column();entry.addView(labels,new LinearLayout.LayoutParams(0,-2,1));add(labels,text(label,15,INK,true),0);add(labels,text(hint,12,DIM,false),3);
        entry.addView(text("›",24,TEAL,false));entry.setFocusable(true);entry.setOnClickListener(v->perform.run());add(parent,entry,gap);
    }
    private void action(String label,Runnable perform){footer.setVisibility(View.VISIBLE);Button b=button(label,true);b.setOnClickListener(v->perform.run());add(footer,b,0);}
    private Button button(String label,boolean fill){Button b=new Button(this);b.setText(label);b.setAllCaps(false);b.setTextSize(15);b.setTextColor(fill?0xff082b29:TEAL);b.setTypeface(null,Typeface.BOLD);
        b.setMinimumHeight(dp(48));b.setMinHeight(dp(48));b.setPadding(0,0,0,0);b.setStateListAnimator(null);b.setBackground(ripple(fill?TEAL:0,13,0));return b;}
    private TextView text(String value,int size,int color,boolean bold){TextView t=new TextView(this);t.setText(value);t.setTextColor(color);t.setTextSize(size);t.setLineSpacing(dp(2),1);if(bold)t.setTypeface(null,Typeface.BOLD);return t;}
    private int dp(int size){return Math.round(size*getResources().getDisplayMetrics().density);}
    private LinearLayout row(){LinearLayout l=new LinearLayout(this);l.setGravity(Gravity.CENTER_VERTICAL);return l;}
    private LinearLayout column(){LinearLayout l=new LinearLayout(this);l.setOrientation(LinearLayout.VERTICAL);return l;}
    private LinearLayout card(){LinearLayout l=column();l.setPadding(dp(14),dp(12),dp(14),dp(12));l.setBackground(shape(PANEL,15,LINE));return l;}
    private void add(LinearLayout parent,View child,int gap){LinearLayout.LayoutParams p=new LinearLayout.LayoutParams(-1,-2);p.topMargin=dp(gap);parent.addView(child,p);}
    private GradientDrawable shape(int color,int radius,int line){GradientDrawable d=new GradientDrawable();d.setColor(color);d.setCornerRadius(dp(radius));if(line!=0)d.setStroke(dp(1),line);return d;}
    private RippleDrawable ripple(int color,int radius,int line){return new RippleDrawable(ColorStateList.valueOf(0x2665e2c9),shape(color,radius,line),shape(0xffffffff,radius,0));}
}
