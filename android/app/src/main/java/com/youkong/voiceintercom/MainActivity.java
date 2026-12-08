package com.youkong.voiceintercom;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.app.DatePickerDialog;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.media.AudioManager;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.widget.*;
import org.json.JSONArray;
import org.json.JSONObject;
import java.net.URI;
import java.util.concurrent.TimeUnit;
import okhttp3.*;

public final class MainActivity extends Activity {
    private static final int INK = Color.rgb(226, 237, 249);
    private static final int GREEN = Color.rgb(67, 226, 199);
    private static final int PANEL = Color.rgb(17, 34, 55);
    private static final int MUTED = Color.rgb(133, 156, 181);
    private final Handler main = new Handler(Looper.getMainLooper());
    private CallState call = new CallState();
    private CallService calls;
    private boolean bound;
    private boolean pendingSettingsReload;
    private android.content.Intent pendingCallIntent;
    private final Runnable callObserver = this::render;
    private final OkHttpClient client = new OkHttpClient.Builder().pingInterval(20, TimeUnit.SECONDS).build();
    private SharedPreferences preferences;
    private WebSocket telemetrySocket;
    private TelemetryState telemetry = new TelemetryState();
    private final Runnable telemetryReconnect = this::connectTelemetry;
    private JSONArray iceServers;
    private String server, device, localId;
    private String message = "准备连接服务";
    private String transport = "连接中";
    private boolean visible, registered, muted, speaker = true;
    private int pendingPermissionAction;
    private long connectedAt;
    private long telemetryRenderedAt;
    private TextView connectionLabel, statusLabel, subtitleLabel, deviceLabel, durationLabel, diagnostics;
    private TextView deviceOnline, powerSummary, radarSummary, breathValue, heartValue, distanceValue, breathNote, heartNote, distanceNote;
    private LinearLayout vitalsPanel, sensingDetails;
    private TextView sensingPreview, sensingChevron, sensingStatus;
    private IntercomTabs homeTabs;
    private final ScrollView[] pages=new ScrollView[3];
    private int currentTab;
    private View wifiShortcut, settingsButton;
    private TextView profileName, profileDevice, profileServer, profileGroup;
    private LinearLayout audioControls;
    private RadarVisual radarVisual;
    private IncomingPulseView incomingPulse;
    private long presentedIncoming=-1;
    private boolean resumed;
    private ScrollView homeScroll;
    private LinearLayout incomingActions;
    private TrendView breathTrend, heartTrend;
    private PresenceTimeline timeline;
    private TextView historyPeriod, historySummary, historySelection;
    private AlertCenter alerts;

    private LinearLayout historyRows;
    private Button historyHour, historyToday, historyDate;
    private Call historyRequest;
    private int historyGeneration;
    private boolean historyHourly = true;
    private java.util.Calendar historyDay = java.util.Calendar.getInstance();
    private long historyFetchedAt;
    private Button callButton, answerButton, rejectButton, hangupButton, muteButton, speakerButton;
    private final Runnable clock = new Runnable() {
        public void run() {
            if (!visible) return;
            if (call.phase == CallState.Phase.CONNECTED) {
                long seconds = (System.currentTimeMillis() - connectedAt) / 1000;
                durationLabel.setText(String.format(java.util.Locale.ROOT, "%02d:%02d", seconds / 60, seconds % 60));
            }
            if(android.os.SystemClock.elapsedRealtime()-telemetryRenderedAt>=5000)renderTelemetry();
            if(android.os.SystemClock.elapsedRealtime()-historyFetchedAt>=30000 && historyRequest==null && (historyHourly || historyIsToday()))loadHistory();
            main.postDelayed(this, 1000);
        }
    };

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        preferences = getSharedPreferences("intercom", MODE_PRIVATE);
        server = preferences.getString("server", "https://voice.2811.top");
        device = preferences.getString("device", "189833342344184");
        localId = preferences.getString("local", "web_client_001");
        setVolumeControlStream(AudioManager.STREAM_VOICE_CALL);
        pendingCallIntent = getIntent();
        prepareIncomingWindow(pendingCallIntent);
        buildUi();
        if(state!=null)selectTab(Math.max(0,Math.min(2,state.getInt("home-tab"))));
        requestNotificationPermission();
    }
    @Override protected void onSaveInstanceState(Bundle state){super.onSaveInstanceState(state);state.putInt("home-tab",currentTab);}
    @Override public void onBackPressed(){if(currentTab!=0){selectTab(0);return;}super.onBackPressed();}

    private final android.content.ServiceConnection serviceConnection = new android.content.ServiceConnection() {
        @Override public void onServiceConnected(android.content.ComponentName name, android.os.IBinder binder) {
            calls = ((CallService.LocalBinder) binder).service();
            calls.attach(callObserver);
            if(pendingSettingsReload){pendingSettingsReload=false;calls.reloadSettings();}
            render(); handleCallIntent();
        }
        @Override public void onServiceDisconnected(android.content.ComponentName name) {
            calls = null; call = new CallState(); registered = false; iceServers = null;
            transport = "后台服务已停止，请重新打开 App"; render();
        }
    };
    @Override public void onStart() {
        super.onStart(); visible = true;
        android.content.Intent service = new android.content.Intent(this, CallService.class);
        if (Build.VERSION.SDK_INT >= 26) startForegroundService(service); else startService(service);
        bound = bindService(service, serviceConnection, BIND_AUTO_CREATE);
        connectTelemetry(); loadHistory(); main.post(clock);
    }
    @Override public void onResume() { super.onResume(); resumed=true;refreshProfile();handleCallIntent();presentIncoming(); }
    @Override public void onPause(){resumed=false;super.onPause();}
    private void presentIncoming(){
        if(calls==null || !resumed || !hasWindowFocus() || isFinishing())return;
        long token=calls.incomingToken();if(token<0 || token==presentedIncoming)return;
        presentedIncoming=token;
        startActivity(new android.content.Intent(this,IncomingCallActivity.class).setAction("incoming")
                .putExtra(CallService.EXTRA_TOKEN,token).addFlags(android.content.Intent.FLAG_ACTIVITY_SINGLE_TOP));
    }
    @Override public void onNewIntent(android.content.Intent intent) {
        super.onNewIntent(intent); setIntent(intent); pendingCallIntent = intent;
        prepareIncomingWindow(intent); handleCallIntent();
    }
    private void prepareIncomingWindow(android.content.Intent intent) {
        if (intent == null || intent.getLongExtra(CallService.EXTRA_TOKEN, -1) < 0) return;
        if (Build.VERSION.SDK_INT >= 27) { setShowWhenLocked(true); setTurnScreenOn(true); }
        else getWindow().addFlags(WindowManager.LayoutParams.FLAG_SHOW_WHEN_LOCKED | WindowManager.LayoutParams.FLAG_TURN_SCREEN_ON);
    }
    @Override public void onStop() {
        visible = false; incomingPulse.setRinging(false); main.removeCallbacks(clock); main.removeCallbacks(telemetryReconnect);
        disconnectTelemetry();
        cancelHistory();
        if (calls != null) calls.detach(callObserver);
        if (bound) { unbindService(serviceConnection); bound = false; }
        calls = null;
        super.onStop();
    }
    @Override public void onDestroy() {
        if(alerts!=null)alerts.close();
        main.removeCallbacksAndMessages(null);
        client.dispatcher().executorService().shutdown(); super.onDestroy();
    }
    private void handleCallIntent() {
        if (calls == null || pendingCallIntent == null || !hasWindowFocus()) return;
        android.content.Intent intent = pendingCallIntent; pendingCallIntent = null;
        if(CallService.VIEW_ALERTS.equals(intent.getAction())){showCallAlerts();return;}
        if (!calls.isCurrentCall(intent.getLongExtra(CallService.EXTRA_TOKEN, -1))) return;
        if (CallService.ACTION_ANSWER.equals(intent.getAction())) microphone(2);
    }
    @Override public void onWindowFocusChanged(boolean focused) {
        super.onWindowFocusChanged(focused); if (focused) {handleCallIntent();presentIncoming();}
    }
    private void requestNotificationPermission() {
        if (Build.VERSION.SDK_INT >= 33 && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED)
            requestPermissions(new String[]{Manifest.permission.POST_NOTIFICATIONS}, 8);
    }
    private void microphone(int action) {
        if (calls == null) return;
        if (checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED) {
            if (action == 1) calls.dial(); else calls.accept();
        } else { pendingPermissionAction = action; requestPermissions(new String[]{Manifest.permission.RECORD_AUDIO}, 7); }
    }
    @Override public void onRequestPermissionsResult(int request, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(request, permissions, results);
        if (request == 7) {
            int action = pendingPermissionAction; pendingPermissionAction = 0;
            if (results.length > 0 && results[0] == PackageManager.PERMISSION_GRANTED) microphone(action);
            else Toast.makeText(this, "需要麦克风权限才能通话", Toast.LENGTH_LONG).show();
        } else if (request == 8 && (results.length == 0 || results[0] != PackageManager.PERMISSION_GRANTED)) {
            Toast.makeText(this, "请在设置中允许通知，否则后台来电无法显示", Toast.LENGTH_LONG).show();
        }
    }
    private void end(String reason, boolean notify) { if (calls != null) calls.end(reason, notify); }

    private int dp(int value) { return Math.round(value * getResources().getDisplayMetrics().density); }
    private TextView text(String value, int size, int color) {
        TextView view = new TextView(this); view.setText(value); view.setTextSize(size); view.setTextColor(color);
        return view;
    }
    private GradientDrawable background(int color, int radius) {
        GradientDrawable drawable = new GradientDrawable(); drawable.setColor(color); drawable.setCornerRadius(dp(radius));
        return drawable;
    }
    private Button button(String label, int color, int textColor, Runnable action) {
        Button button = new Button(this); button.setText(label); button.setTextSize(16); button.setTextColor(textColor);
        button.setAllCaps(false); button.setBackground(background(color, 16)); button.setElevation(dp(0));
        LinearLayout.LayoutParams layout = new LinearLayout.LayoutParams(-1, dp(54)); layout.topMargin = dp(10);
        button.setLayoutParams(layout); button.setOnClickListener(v -> action.run()); return button;
    }
    private void buildUi() {
        final int night=0xff081323;
        getWindow().setStatusBarColor(night);getWindow().setNavigationBarColor(0xff0d1d2f);
        LinearLayout screen=new LinearLayout(this);screen.setOrientation(LinearLayout.VERTICAL);screen.setBackgroundColor(night);
        FrameLayout pagesHost=new FrameLayout(this);screen.addView(pagesHost,new LinearLayout.LayoutParams(-1,0,1));
        LinearLayout root=tabPage(pagesHost,0);homeScroll=pages[0];
        LinearLayout records=tabPage(pagesHost,1),profile=tabPage(pagesHost,2);
        homeTabs=new IntercomTabs(this,this::selectTab);screen.addView(homeTabs);
        if(Build.VERSION.SDK_INT>=35)screen.setOnApplyWindowInsetsListener((v,insets)->{
            android.graphics.Insets bars=insets.getInsets(android.view.WindowInsets.Type.systemBars()|android.view.WindowInsets.Type.displayCutout());
            screen.setPadding(bars.left,bars.top,bars.right,bars.bottom);return insets;
        });
        setContentView(screen);
        LinearLayout card = new LinearLayout(this); card.setOrientation(LinearLayout.VERTICAL);
        card.setPadding(dp(18),dp(16),dp(18),dp(16));
        GradientDrawable hero=new GradientDrawable(GradientDrawable.Orientation.TL_BR,new int[]{Color.rgb(19,45,66),Color.rgb(14,27,46)});hero.setCornerRadius(dp(24));hero.setStroke(dp(1),Color.rgb(34,66,87));card.setBackground(hero);
        LinearLayout.LayoutParams cardLayout = new LinearLayout.LayoutParams(-1, -2);
        root.addView(card, cardLayout);
        LinearLayout deviceRow=new LinearLayout(this);deviceRow.setGravity(Gravity.CENTER_VERTICAL);card.addView(deviceRow);
        ImageView deviceIcon=shortcutIcon(R.drawable.ic_ringing_handset,40);
        deviceRow.addView(deviceIcon,new LinearLayout.LayoutParams(dp(40),dp(40)));
        LinearLayout deviceText=new LinearLayout(this);deviceText.setOrientation(LinearLayout.VERTICAL);deviceText.setPadding(dp(11),0,dp(8),0);
        deviceRow.addView(deviceText,new LinearLayout.LayoutParams(0,-2,1));
        TextView deviceTitle=text("对讲设备",16,INK);deviceTitle.setTypeface(null,Typeface.BOLD);deviceText.addView(deviceTitle);
        deviceLabel=text(device,11,MUTED);deviceLabel.setSingleLine(true);deviceLabel.setEllipsize(android.text.TextUtils.TruncateAt.MIDDLE);deviceText.addView(deviceLabel);
        deviceOnline=text("● 在线待确认",11,MUTED);deviceRow.addView(deviceOnline);
        incomingPulse=new IncomingPulseView(this);incomingPulse.setVisibility(View.GONE);card.addView(incomingPulse,new LinearLayout.LayoutParams(-1,dp(106)));
        LinearLayout statusRow=new LinearLayout(this);statusRow.setGravity(Gravity.CENTER_VERTICAL);card.addView(statusRow);
        statusRow.setPadding(0,dp(10),0,0);
        statusLabel=text("待机",22,INK);statusLabel.setTypeface(null,Typeface.BOLD);statusRow.addView(statusLabel,new LinearLayout.LayoutParams(0,-2,1));
        durationLabel=text("",18,GREEN);durationLabel.setFontFeatureSettings("tnum");statusRow.addView(durationLabel);
        connectionLabel=text("连接服务中",12,MUTED);connectionLabel.setPadding(0,dp(9),0,0);card.addView(connectionLabel);
        subtitleLabel=text(message,12,MUTED);subtitleLabel.setPadding(0,dp(7),0,0);card.addView(subtitleLabel);
        callButton=button("呼叫设备",GREEN,Color.rgb(6,41,45),()->microphone(1));callButton.setTypeface(null,Typeface.BOLD);card.addView(callButton);
        incomingActions=new LinearLayout(this);card.addView(incomingActions);
        rejectButton=button("拒接",Color.rgb(105,49,63),Color.rgb(255,214,215),()->end("已拒接",true));
        answerButton=button("接听来电",GREEN,Color.rgb(6,41,45),()->microphone(2));
        for(Button action:new Button[]{rejectButton,answerButton}){LinearLayout.LayoutParams slot=new LinearLayout.LayoutParams(0,dp(56),1);slot.topMargin=dp(12);if(action==answerButton)slot.leftMargin=dp(10);incomingActions.addView(action,slot);}
        hangupButton=button("挂断通话",Color.rgb(75,37,49),Color.rgb(255,153,155),()->end("通话已结束",true));card.addView(hangupButton);
        LinearLayout controls = new LinearLayout(this); audioControls=controls; card.addView(controls);
        muteButton = button("麦克风开", PANEL, INK, () -> {
            if (calls != null) calls.toggleMute();
        });
        speakerButton = button("扬声器", PANEL, INK, () -> { if (calls != null) calls.toggleSpeaker(); });
        LinearLayout.LayoutParams half = new LinearLayout.LayoutParams(0, dp(52), 1); half.topMargin = dp(10); half.rightMargin = dp(6);
        controls.addView(muteButton, half);
        LinearLayout.LayoutParams half2 = new LinearLayout.LayoutParams(0, dp(52), 1); half2.topMargin = dp(10); half2.leftMargin = dp(6);
        controls.addView(speakerButton, half2);

        LinearLayout sensing=new LinearLayout(this);sensing.setGravity(Gravity.CENTER_VERTICAL);sensing.setPadding(dp(15),0,dp(15),0);
        sensing.setMinimumHeight(dp(54));sensing.setBackground(background(PANEL,15));sensing.setFocusable(true);
        LinearLayout.LayoutParams sensingLp=new LinearLayout.LayoutParams(-1,-2);sensingLp.topMargin=dp(10);root.addView(sensing,sensingLp);
        TextView sensingTitle=text("空间感知",15,INK);sensingTitle.setTypeface(null,Typeface.BOLD);sensing.addView(sensingTitle,new LinearLayout.LayoutParams(0,-2,1));
        sensingPreview=text("未接收",11,MUTED);sensingPreview.setTypeface(null,Typeface.BOLD);
        sensingPreview.setPadding(dp(9),dp(4),dp(9),dp(4));sensing.addView(sensingPreview);
        sensingChevron=text("  ⌃",18,GREEN);sensing.addView(sensingChevron);sensing.setSelected(true);
        sensingDetails=new LinearLayout(this);sensingDetails.setOrientation(LinearLayout.VERTICAL);
        root.addView(sensingDetails);
        sensing.setOnClickListener(v->{boolean expand=sensingDetails.getVisibility()!=View.VISIBLE;sensingDetails.setVisibility(expand?View.VISIBLE:View.GONE);
            sensingChevron.setText(expand?"  ⌃":"  ⌄");sensing.setSelected(expand);if(expand)sensingDetails.post(()->homeScroll.smoothScrollTo(0,sensing.getTop()));});
        LinearLayout overview=new LinearLayout(this);overview.setGravity(Gravity.CENTER_VERTICAL);
        overview.setPadding(dp(12),dp(8),dp(16),dp(8));overview.setBackground(background(0xff12263a,16));
        LinearLayout.LayoutParams overviewSlot=new LinearLayout.LayoutParams(-1,-2);overviewSlot.topMargin=dp(8);sensingDetails.addView(overview,overviewSlot);
        radarVisual=new RadarVisual(this);overview.addView(radarVisual,new LinearLayout.LayoutParams(dp(88),dp(88)));
        LinearLayout radarCopy=new LinearLayout(this);radarCopy.setOrientation(LinearLayout.VERTICAL);radarCopy.setPadding(dp(12),0,0,0);
        overview.addView(radarCopy,new LinearLayout.LayoutParams(0,-2,1));
        sensingStatus=text("等待设备上报",19,INK);sensingStatus.setTypeface(null,Typeface.BOLD);radarCopy.addView(sensingStatus);
        radarSummary=text("收到感知数据后会自动更新",12,MUTED);radarSummary.setPadding(0,dp(4),0,0);radarSummary.setLineSpacing(dp(2),1);radarCopy.addView(radarSummary);
        vitalsPanel=new LinearLayout(this);vitalsPanel.setOrientation(LinearLayout.VERTICAL);sensingDetails.addView(vitalsPanel);
        LinearLayout metrics=new LinearLayout(this);vitalsPanel.addView(metrics);
        TextView[] breathing=metric(metrics,"呼吸频率","次 / 分",GREEN);breathValue=breathing[0];breathNote=breathing[1];
        TextView[] heart=metric(metrics,"心率","次 / 分",Color.rgb(255,154,133));heartValue=heart[0];heartNote=heart[1];
        TextView[] distance=metric(metrics,"目标距离","cm",Color.rgb(117,188,255));distanceValue=distance[0];distanceNote=distance[1];
        LinearLayout trends=new LinearLayout(this);vitalsPanel.addView(trends);
        breathTrend=trend(trends,"呼吸趋势",GREEN,40);heartTrend=trend(trends,"心率趋势",Color.rgb(255,154,133),120);
        TextView trendNote=text("近 2 分钟实际上报值 · 静坐并让雷达朝向胸口",11,MUTED);trendNote.setPadding(0,dp(9),0,0);vitalsPanel.addView(trendNote);
        powerSummary=text("",11,MUTED);powerSummary.setPadding(dp(4),dp(12),0,0);sensingDetails.addView(powerSummary);
        diagnostics=text("",11,MUTED);diagnostics.setPadding(0,dp(10),0,0);diagnostics.setTextIsSelectable(true);diagnostics.setVisibility(View.GONE);
        alerts=new AlertCenter(this);records.addView(alerts.entry,new LinearLayout.LayoutParams(-1,-2));
        buildHistory(records);
        LinearLayout identity=new LinearLayout(this);identity.setGravity(Gravity.CENTER_VERTICAL);identity.setPadding(dp(14),dp(14),dp(14),dp(14));
        identity.setBackground(background(0xff172f46,18));profile.addView(identity,new LinearLayout.LayoutParams(-1,-2));
        identity.addView(shortcutIcon(R.drawable.ic_profile_nav,48),new LinearLayout.LayoutParams(dp(48),dp(48)));
        LinearLayout names=new LinearLayout(this);names.setOrientation(LinearLayout.VERTICAL);names.setPadding(dp(12),0,0,0);identity.addView(names,new LinearLayout.LayoutParams(0,-2,1));
        profileName=text("值班手机",18,INK);profileName.setTypeface(null,Typeface.BOLD);names.addView(profileName);
        profileGroup=text("",12,MUTED);profileGroup.setPadding(0,dp(3),0,0);names.addView(profileGroup);
        LinearLayout boundInfo=new LinearLayout(this);boundInfo.setOrientation(LinearLayout.VERTICAL);boundInfo.setPadding(dp(14),dp(12),dp(14),dp(12));
        boundInfo.setBackground(background(PANEL,15));LinearLayout.LayoutParams boundLp=new LinearLayout.LayoutParams(-1,-2);boundLp.topMargin=dp(11);profile.addView(boundInfo,boundLp);
        profileDevice=profileRow(boundInfo,"对讲设备");profileServer=profileRow(boundInfo,"服务地址");
        shortcut(profile,R.drawable.ic_profile_nav,"添加设备",null,()->openWorkspace(DeviceWorkspaceActivity.DEVICE),10);
        wifiShortcut=shortcut(profile,R.drawable.ic_wifi_device,"设备配网","设置设备的 Wi-Fi",this::openWifiSetup,10);
        settingsButton=shortcut(profile,R.drawable.ic_connection_settings,"连接设置",null,()->openWorkspace(DeviceWorkspaceActivity.SETTINGS),10);
        shortcut(profile,R.drawable.ic_call_alert,"权限检测","来电与通话权限",()->openWorkspace(DeviceWorkspaceActivity.PERMISSIONS),10);
        shortcut(profile,R.drawable.ic_records_nav,"运行记录",null,this::showDiagnostics,10);
        refreshProfile();
        render();
    }
    private LinearLayout tabPage(FrameLayout host,int index){
        ScrollView scroll=new ScrollView(this);pages[index]=scroll;scroll.setFillViewport(true);scroll.setVerticalScrollBarEnabled(false);
        scroll.setVisibility(index==0?View.VISIBLE:View.GONE);host.addView(scroll,new FrameLayout.LayoutParams(-1,-1));
        LinearLayout content=new LinearLayout(this);content.setOrientation(LinearLayout.VERTICAL);content.setPadding(dp(20),dp(16),dp(20),dp(24));scroll.addView(content);return content;
    }
    private void selectTab(int index){
        if(index!=0&&call.phase!=CallState.Phase.IDLE)return;
        if(currentTab==index){pages[index].smoothScrollTo(0,0);return;}
        pages[currentTab].setVisibility(View.GONE);currentTab=index;pages[index].setVisibility(View.VISIBLE);homeTabs.active(index);
        if(index==2)refreshProfile();
    }
    private ImageView shortcutIcon(int res,int size){ImageView icon=new ImageView(this);icon.setImageResource(res);icon.setColorFilter(GREEN);
        int inset=dp(size/4);icon.setPadding(inset,inset,inset,inset);icon.setBackground(background(0xff1d414a,11));icon.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);return icon;}
    private View shortcut(LinearLayout parent,int icon,String title,String hint,Runnable action,int top){
        LinearLayout row=new LinearLayout(this);row.setGravity(Gravity.CENTER_VERTICAL);row.setPadding(dp(12),dp(9),dp(13),dp(9));
        row.setBackground(new android.graphics.drawable.RippleDrawable(android.content.res.ColorStateList.valueOf(0x2743e2c7),background(PANEL,15),null));
        row.setMinimumHeight(dp(53));row.setOnClickListener(v->action.run());row.setFocusable(true);
        row.addView(shortcutIcon(icon,34),new LinearLayout.LayoutParams(dp(34),dp(34)));
        LinearLayout labels=new LinearLayout(this);labels.setOrientation(LinearLayout.VERTICAL);labels.setPadding(dp(10),0,dp(7),0);row.addView(labels,new LinearLayout.LayoutParams(0,-2,1));
        TextView heading=text(title,15,INK);heading.setTypeface(null,Typeface.BOLD);labels.addView(heading);
        if(hint!=null)labels.addView(text(hint,12,0xffa4bacb));row.addView(text("›",23,GREEN));
        LinearLayout.LayoutParams layout=new LinearLayout.LayoutParams(-1,-2);layout.topMargin=dp(top);parent.addView(row,layout);return row;
    }
    private TextView profileRow(LinearLayout card,String label){
        LinearLayout row=new LinearLayout(this);row.setGravity(Gravity.CENTER_VERTICAL);row.setMinimumHeight(dp(32));card.addView(row);
        row.addView(text(label,13,0xffa4bacb),new LinearLayout.LayoutParams(dp(80),-2));TextView value=text("",13,INK);
        value.setGravity(Gravity.END);value.setSingleLine();value.setEllipsize(android.text.TextUtils.TruncateAt.MIDDLE);row.addView(value,new LinearLayout.LayoutParams(0,-2,1));return value;
    }
    private void refreshProfile(){if(profileName==null)return;profileName.setText(CallService.phoneName(preferences));profileGroup.setText("接听组 · "+localId);
        profileDevice.setText(device);String host=android.net.Uri.parse(server).getHost();profileServer.setText(host==null?server:host);}
    private void openWifiSetup(){startActivity(new android.content.Intent(this,NearbyProvisionActivity.class)
            .putExtra(NearbyProvisionActivity.WIFI,true).putExtra(WifiProvisionActivity.DEVICE_ID,device));overridePendingTransition(0,0);}
    private void openWorkspace(String page){startActivityForResult(new android.content.Intent(this,DeviceWorkspaceActivity.class)
            .putExtra(DeviceWorkspaceActivity.PAGE,page),43);}
    private boolean historyIsToday(){
        java.util.Calendar today=java.util.Calendar.getInstance();
        return today.get(java.util.Calendar.YEAR)==historyDay.get(java.util.Calendar.YEAR) && today.get(java.util.Calendar.DAY_OF_YEAR)==historyDay.get(java.util.Calendar.DAY_OF_YEAR);
    }
    private void showCallAlerts(){alerts.open();}
    private void buildHistory(LinearLayout root){
        LinearLayout box=new LinearLayout(this);box.setOrientation(LinearLayout.VERTICAL);box.setPadding(dp(14),dp(16),dp(14),dp(14));box.setBackground(background(PANEL,18));
        LinearLayout.LayoutParams lp=new LinearLayout.LayoutParams(-1,-2);lp.topMargin=dp(16);root.addView(box,lp);
        LinearLayout heading=new LinearLayout(this);heading.setGravity(Gravity.CENTER_VERTICAL);box.addView(heading);
        TextView title=text("感知时间线",16,INK);title.setTypeface(null,Typeface.BOLD);heading.addView(title,new LinearLayout.LayoutParams(0,-2,1));
        historyPeriod=text("最近 1 小时",11,MUTED);historyPeriod.setPadding(0,dp(6),0,0);box.addView(historyPeriod);
        LinearLayout filters=new LinearLayout(this);box.addView(filters);
        historyHour=button("近1小时",PANEL,INK,()->{historyHourly=true;historyDay=java.util.Calendar.getInstance();loadHistory();});
        historyToday=button("今天",PANEL,INK,()->{historyHourly=false;historyDay=java.util.Calendar.getInstance();loadHistory();});
        historyDate=button("选日期",PANEL,INK,this::chooseHistoryDate);
        for(Button b:new Button[]{historyHour,historyToday,historyDate}){b.setTextSize(12);LinearLayout.LayoutParams chip=new LinearLayout.LayoutParams(0,dp(44),1);chip.topMargin=dp(9);chip.rightMargin=dp(4);filters.addView(b,chip);}
        timeline=new PresenceTimeline(this);box.addView(timeline,new LinearLayout.LayoutParams(-1,dp(72)));
        LinearLayout legend=new LinearLayout(this);box.addView(legend);
        for(String state:new String[]{"absent","still","moving","present","unknown"}){TextView tag=text("● "+PresenceTimeline.label(state),10,state.equals("unknown")?MUTED:PresenceTimeline.color(state));legend.addView(tag,new LinearLayout.LayoutParams(0,-2,1));}
        historySummary=text("正在读取服务器记录…",11,MUTED);historySummary.setPadding(0,dp(13),0,dp(9));box.addView(historySummary);
        historySelection=text("",11,MUTED);box.addView(historySelection);
        historyRows=new LinearLayout(this);historyRows.setOrientation(LinearLayout.VERTICAL);box.addView(historyRows);
        TextView note=text("历史保存 30 天 · 通话或上报空档显示为无数据",10,MUTED);note.setPadding(0,dp(12),0,0);box.addView(note);
    }
    private void chooseHistoryDate(){
        DatePickerDialog dialog=new DatePickerDialog(this,(picker,y,m,d)->{
            historyDay=java.util.Calendar.getInstance();historyDay.set(y,m,d,0,0,0);historyDay.set(java.util.Calendar.MILLISECOND,0);historyHourly=false;loadHistory();
        },historyDay.get(java.util.Calendar.YEAR),historyDay.get(java.util.Calendar.MONTH),historyDay.get(java.util.Calendar.DAY_OF_MONTH));
        java.util.Calendar first=java.util.Calendar.getInstance();first.add(java.util.Calendar.DAY_OF_MONTH,-29);
        dialog.getDatePicker().setMinDate(first.getTimeInMillis());dialog.getDatePicker().setMaxDate(System.currentTimeMillis());dialog.show();
    }
    private void cancelHistory(){historyGeneration++;if(historyRequest!=null)historyRequest.cancel();historyRequest=null;}
    private void loadHistory(){
        if(!visible || timeline==null)return;
        cancelHistory();int generation=historyGeneration;historyFetchedAt=android.os.SystemClock.elapsedRealtime();
        long now=System.currentTimeMillis(),from,to;
        if(historyHourly){from=now-3600000;to=now;historyPeriod.setText("最近 1 小时 · "+new java.text.SimpleDateFormat("MM-dd",java.util.Locale.CHINA).format(new java.util.Date(now)));}
        else{java.util.Calendar start=(java.util.Calendar)historyDay.clone();start.set(java.util.Calendar.HOUR_OF_DAY,0);start.set(java.util.Calendar.MINUTE,0);start.set(java.util.Calendar.SECOND,0);start.set(java.util.Calendar.MILLISECOND,0);from=start.getTimeInMillis();start.add(java.util.Calendar.DAY_OF_MONTH,1);to=Math.min(now,start.getTimeInMillis());historyPeriod.setText(new java.text.SimpleDateFormat("yyyy-MM-dd",java.util.Locale.CHINA).format(new java.util.Date(from))+" · 全天记录");}
        historyHour.setBackground(background(historyHourly?Color.rgb(30,75,78):Color.rgb(27,47,66),12));
        historyToday.setBackground(background(!historyHourly && historyIsToday()?Color.rgb(30,75,78):Color.rgb(27,47,66),12));
        historyDate.setBackground(background(!historyHourly && !historyIsToday()?Color.rgb(30,75,78):Color.rgb(27,47,66),12));
        historySummary.setText("正在读取记录…");historyRows.removeAllViews();historySelection.setText("");timeline.data(new PresenceTimeline.History(),null);
        historyRequest=client.newCall(authorize(new Request.Builder().url(server+"/api/devices/"+device+"/radar-history?from_ms="+from+"&to_ms="+to)).build());
        historyRequest.enqueue(new Callback(){
            @Override public void onFailure(Call request,java.io.IOException error){main.post(()->historyFailed(generation));}
            @Override public void onResponse(Call request,Response response){
                try(Response close=response){if(!response.isSuccessful() || response.body()==null)throw new java.io.IOException("History unavailable");
                    PresenceTimeline.History data=PresenceTimeline.History.parse(new JSONObject(response.body().string()));
                    main.post(()->{if(!visible || generation!=historyGeneration)return;historyRequest=null;renderHistory(data);});
                }catch(Exception error){main.post(()->historyFailed(generation));}
            }
        });
    }
    private void historyFailed(int generation){if(visible && generation==historyGeneration){historyRequest=null;historySummary.setText("历史暂时无法读取，点击日期按钮重试");}}
    private String historyDetail(PresenceTimeline.Segment s){return PresenceTimeline.label(s.state)+"  ·  "+PresenceTimeline.time(s.from)+" — "+PresenceTimeline.time(s.to)+"  ·  "+PresenceTimeline.duration(s.to-s.from);}
    private void renderHistory(PresenceTimeline.History data){
        timeline.data(data,s->historySelection.setText(historyDetail(s)));historyRows.removeAllViews();
        long absent=0,still=0,moving=0,present=0;
        for(PresenceTimeline.Segment s:data.segments){long duration=s.to-s.from;switch(s.state){case "absent":absent+=duration;break;case "still":still+=duration;break;case "moving":moving+=duration;break;case "present":present+=duration;break;}}
        if(absent+still+moving+present==0)historySummary.setText(data.healthy?"这个时段暂无感知记录":"记录保存异常，请稍后重试");
        else historySummary.setText("静止 "+PresenceTimeline.duration(still)+"  ·  活动 "+PresenceTimeline.duration(moving)+"\n无人 "+PresenceTimeline.duration(absent)+(present>0?"  ·  有人 "+PresenceTimeline.duration(present):"")+(data.healthy?"":"\n记录保存异常，可能有缺失"));
        int shown=0;
        for(int i=data.segments.size()-1;i>=0 && shown<4;i--){PresenceTimeline.Segment s=data.segments.get(i);if(s.state.equals("unknown"))continue;shown++;
            LinearLayout row=new LinearLayout(this);row.setGravity(Gravity.CENTER_VERTICAL);row.setPadding(0,dp(12),0,0);historyRows.addView(row);
            TextView dot=text("●",12,PresenceTimeline.color(s.state));dot.setPadding(0,0,dp(10),0);row.addView(dot);
            LinearLayout lines=new LinearLayout(this);lines.setOrientation(LinearLayout.VERTICAL);row.addView(lines,new LinearLayout.LayoutParams(0,-2,1));
            lines.addView(text(PresenceTimeline.label(s.state),13,INK));lines.addView(text(PresenceTimeline.time(s.from)+" — "+PresenceTimeline.time(s.to),10,MUTED));row.addView(text(PresenceTimeline.duration(s.to-s.from),11,MUTED));
            row.setOnClickListener(v->historySelection.setText(historyDetail(s)));
        }
        if(data.segments.size()>4){Button all=button("查看时段列表",Color.rgb(27,47,66),INK,()->{
            int count=Math.min(500,data.segments.size());String[] items=new String[count];
            for(int i=0;i<count;i++)items[i]=historyDetail(data.segments.get(data.segments.size()-1-i));
            new AlertDialog.Builder(this).setTitle("时间轨迹 · 最近 "+count+" 个时段").setItems(items,(dialog,index)->historySelection.setText(items[index])).setNegativeButton("关闭",null).show();
        });all.setTextSize(12);historyRows.addView(all);}
    }
    private TextView[] metric(LinearLayout row,String label,String unit,int color){
        LinearLayout box=new LinearLayout(this);box.setOrientation(LinearLayout.VERTICAL);box.setPadding(dp(12),dp(15),dp(10),dp(13));box.setBackground(background(PANEL,16));
        LinearLayout.LayoutParams lp=new LinearLayout.LayoutParams(0,-2,1);lp.topMargin=dp(12);lp.rightMargin=dp(5);row.addView(box,lp);
        box.addView(text(label,11,MUTED));TextView value=text("—",30,color);value.setTypeface(null,Typeface.BOLD);value.setPadding(0,dp(5),0,0);box.addView(value);box.addView(text(unit,10,MUTED));
        TextView note=text("等待测量",10,MUTED);note.setPadding(0,dp(9),0,0);box.addView(note);return new TextView[]{value,note};
    }
    private TrendView trend(LinearLayout row,String label,int color,int maximum){
        LinearLayout box=new LinearLayout(this);box.setOrientation(LinearLayout.VERTICAL);box.setPadding(dp(12),dp(13),dp(12),dp(10));box.setBackground(background(PANEL,16));
        LinearLayout.LayoutParams lp=new LinearLayout.LayoutParams(0,-2,1);lp.topMargin=dp(10);lp.rightMargin=dp(5);row.addView(box,lp);box.addView(text(label,11,MUTED));
        TrendView chart=new TrendView(this,color,maximum);box.addView(chart,new LinearLayout.LayoutParams(-1,dp(58)));return chart;
    }

    private void render() {
        if(alerts!=null){
            alerts.update(calls==null?null:calls.alertRows(),calls!=null && calls.alertsSynced(),calls!=null && calls.registered,device);
            boolean available=calls==null || calls.call.phase==CallState.Phase.IDLE;
            alerts.entry.setVisibility(available?View.VISIBLE:View.GONE);if(!available)alerts.close();
        }
        if (calls != null) {
            call = calls.call; registered = calls.registered; iceServers = calls.iceServers;
            message = calls.message; transport = calls.transport; muted = calls.muted;
            speaker = calls.speaker; connectedAt = calls.connectedAt;
        }
        boolean awaitingService = calls == null && pendingCallIntent != null
                && pendingCallIntent.getLongExtra(CallService.EXTRA_TOKEN, -1) >= 0;
        boolean active = call.phase != CallState.Phase.IDLE || awaitingService;
        if(active&&currentTab!=0)selectTab(0);
        if (Build.VERSION.SDK_INT >= 27) { setShowWhenLocked(active); setTurnScreenOn(call.phase == CallState.Phase.INCOMING || awaitingService); }
        else if (active) getWindow().addFlags(WindowManager.LayoutParams.FLAG_SHOW_WHEN_LOCKED | WindowManager.LayoutParams.FLAG_TURN_SCREEN_ON);
        else getWindow().clearFlags(WindowManager.LayoutParams.FLAG_SHOW_WHEN_LOCKED | WindowManager.LayoutParams.FLAG_TURN_SCREEN_ON);
        connectionLabel.setText(transport);
        connectionLabel.setVisibility(!registered&&!active?View.VISIBLE:View.GONE);
        deviceLabel.setText(device);
        String status;
        switch (call.phase) {
            case INCOMING: status = "设备来电"; break;
            case DIALING: status = "正在呼叫"; break;
            case CONNECTING: status = "正在接通"; break;
            case CONNECTED: status = "通话中"; break;
            default: status = "待机";
        }
        statusLabel.setText(status);subtitleLabel.setText(message);
        subtitleLabel.setVisibility(call.phase!=CallState.Phase.CONNECTED&&message!=null&&!message.isEmpty()&&
            !message.equals(status)&&!message.equals(transport)&&(!active?registered&&!message.equals("可以呼叫，或等待设备来电"):true)?View.VISIBLE:View.GONE);
        if (call.phase == CallState.Phase.CONNECTED) {
            long seconds=Math.max(0,(System.currentTimeMillis()-connectedAt)/1000);
            durationLabel.setText(String.format(java.util.Locale.ROOT,"%02d:%02d",seconds/60,seconds%60));
        }
        durationLabel.setVisibility(call.phase==CallState.Phase.CONNECTED?View.VISIBLE:View.GONE);
        boolean idle = call.phase == CallState.Phase.IDLE;
        boolean incoming = call.phase == CallState.Phase.INCOMING;
        if(incoming && incomingPulse.getVisibility()!=View.VISIBLE) homeScroll.post(()->homeScroll.smoothScrollTo(0,Math.max(0,((View)incomingPulse.getParent()).getTop()-dp(10))));
        incomingPulse.setVisibility(incoming?View.VISIBLE:View.GONE);incomingPulse.setRinging(visible && incoming);
        callButton.setVisibility(idle ? View.VISIBLE : View.GONE);
        callButton.setEnabled(registered && iceServers != null);
        callButton.setAlpha(callButton.isEnabled() ? 1f : 0.45f);
        incomingActions.setVisibility(incoming?View.VISIBLE:View.GONE);
        answerButton.setVisibility(incoming ? View.VISIBLE : View.GONE);
        rejectButton.setVisibility(incoming ? View.VISIBLE : View.GONE);
        hangupButton.setVisibility(!idle && !incoming ? View.VISIBLE : View.GONE);
        muteButton.setEnabled(!idle && !incoming); speakerButton.setEnabled(!idle && !incoming);
        audioControls.setVisibility(!idle && !incoming ? View.VISIBLE : View.GONE);
        muteButton.setText(muted ? "麦克风关" : "麦克风开"); speakerButton.setText(speaker ? "扬声器" : "听筒");
        settingsButton.setEnabled(idle);settingsButton.setAlpha(idle?1f:.55f);wifiShortcut.setEnabled(idle);wifiShortcut.setAlpha(idle?1f:.55f);
        diagnostics.setText(calls == null ? "等待后台服务" : calls.history.toString());
        renderTelemetry();
        presentIncoming();
    }
    private void renderTelemetry() {
        long now=android.os.SystemClock.elapsedRealtime();
        telemetryRenderedAt=now;
        boolean active=call.phase!=CallState.Phase.IDLE, audioLive=call.phase==CallState.Phase.CONNECTED;
        boolean online=audioLive||telemetry.online(now)||telemetry.powerLive(now), radarLive=telemetry.radarLive(now);
        powerSummary.setText(telemetry.powerLabel(now,active));
        powerSummary.setVisibility(telemetry.powerAge>=0?View.VISIBLE:View.GONE);
        powerSummary.setTextColor(telemetry.powerLive(now)?GREEN:MUTED);
        deviceOnline.setText(online?"● 在线":"● 在线待确认");
        deviceOnline.setTextColor(online?GREEN:MUTED);
        TelemetryState.Sensing status=telemetry.sensing(now,active);
        String model=telemetry.vitals()?"60 GHz 雷达":"r24d".equals(telemetry.model)?"24 GHz 雷达":"感知模块";
        String update=model+" · "+Math.max(0,(telemetry.serverAge+telemetry.elapsed(now))/1000)+" 秒前更新";
        String badge=radarLive?"实时":"未接收", title, detail=update;
        switch(status){
            case WAITING: title="等待设备上报";detail="收到感知数据后会自动更新";break;
            case STALE: badge="待刷新";title="感知数据暂未更新";detail="等待设备发来最新数据";break;
            case PAUSED: badge="通话中";title="感知上报已暂停";detail="设备仍在采集，挂断后自动更新";break;
            case VITALS: title="生命体征已更新";detail="目标状态待确认\n"+update;break;
            case UNCLASSIFIED: title="感知在线";detail="目标状态待确认\n"+update;break;
            default: title=RadarVisual.label(telemetry.targetState(now));break;
        }
        sensingPreview.setText(badge);sensingPreview.setTextColor(radarLive&&!active?GREEN:MUTED);
        sensingPreview.setBackground(background(radarLive&&!active?0xff1c4149:0xff1b2d40,10));
        sensingStatus.setText(title);radarSummary.setText(detail);radarVisual.state(status);
        vitalsPanel.setVisibility("r24d".equals(telemetry.model)?View.GONE:View.VISIBLE);
        metricValue(breathValue,breathNote,telemetry.breath,telemetry.breathAge,now,active);
        metricValue(heartValue,heartNote,telemetry.heart,telemetry.heartAge,now,active);
        metricValue(distanceValue,distanceNote,telemetry.distance,telemetry.distanceAge,now,active);
        breathTrend.invalidate();heartTrend.invalidate();
    }
    private void metricValue(TextView value,TextView note,int reading,long fieldAge,long now,boolean active){
        boolean fresh=telemetry.fresh(fieldAge,now);
        value.setText(reading>0&&(fresh||active)?String.valueOf(reading):"—");
        value.setAlpha(fresh?1f:0.45f);
        if(reading==0)note.setText("尚无有效测量");
        else if(reading<0)note.setText("等待测量");
        else if(fresh)note.setText("约 "+Math.max(0,(fieldAge+telemetry.serverAge+telemetry.elapsed(now))/1000)+" 秒前上报");
        else note.setText(active?"缓存 · 通话后刷新":"数据已过期");
    }
    private void connectTelemetry(){
        if(!visible||telemetrySocket!=null)return;
        String url=server.replaceFirst("^https://","wss://")+"/telemetry?device="+device;
        telemetrySocket=client.newWebSocket(authorize(new Request.Builder().url(url)).build(),new WebSocketListener(){
            @Override public void onOpen(WebSocket ws,Response response){main.post(()->{if(telemetrySocket==ws){telemetry.socketOpen=true;renderTelemetry();}});}
            @Override public void onMessage(WebSocket ws,String value){main.post(()->{
                if(telemetrySocket!=ws||!visible)return;
                try{
                    JSONObject envelope=new JSONObject(value);
                    if(!device.equals(envelope.optString("device")))return;
                    JSONObject power=envelope.optJSONObject("power");
                    if(power!=null){
                        telemetry.powerAge=envelope.optLong("power_age_ms",-1);
                        telemetry.powerReceivedMono=android.os.SystemClock.elapsedRealtime();
                        telemetry.powerSource=power.optString("source","unknown");
                        telemetry.batteryMv=power.optInt("battery_mv",-1);telemetry.batteryPercent=power.optInt("battery_percent",-1);
                        telemetry.externalPresent=power.optInt("external_present",-1);telemetry.charging=power.optInt("charging",-1);
                    }
                    JSONObject data=envelope.optJSONObject("radar");if(data==null){renderTelemetry();return;}
                    String model=data.optString("radar");
                    if(!model.equals(telemetry.model)||data.optLong("uptime_ms")<lastRadarUptime){breathTrend.clear();heartTrend.clear();}
                    long nextReport=envelope.optLong("received_at_ms"),now=android.os.SystemClock.elapsedRealtime();
                    telemetry.model=model;telemetry.serverAge=envelope.optLong("age_ms",-1);telemetry.receivedMono=now;
                    telemetry.rxAge=data.optLong("rx_age_ms",-1);telemetry.breathAge=data.optLong("breath_age_ms",-1);telemetry.heartAge=data.optLong("heart_age_ms",-1);telemetry.distanceAge=data.optLong("distance_age_ms",-1);
                    telemetry.presence=data.optInt("presence",-1);telemetry.activity=data.optInt("activity",-1);telemetry.motion=data.optInt("motion",-1);
                    telemetry.breath=data.optInt("breath",-1);telemetry.heart=data.optInt("heart",-1);telemetry.distance=data.optInt("distance_cm",-1);
                    if(nextReport!=telemetry.reportId){
                        if(telemetry.fresh(telemetry.breathAge,now))breathTrend.add(now-telemetry.breathAge-telemetry.serverAge,telemetry.breath);
                        if(telemetry.fresh(telemetry.heartAge,now))heartTrend.add(now-telemetry.heartAge-telemetry.serverAge,telemetry.heart);
                    }
                    telemetry.reportId=nextReport;lastRadarUptime=data.optLong("uptime_ms");renderTelemetry();
                }catch(Exception ignored){/* Observation errors never terminate a call. */}
            });}
            @Override public void onFailure(WebSocket ws,Throwable error,Response response){main.post(()->telemetryLost(ws));}
            @Override public void onClosed(WebSocket ws,int code,String reason){main.post(()->telemetryLost(ws));}
        });
    }
    private long lastRadarUptime;
    private void telemetryLost(WebSocket ws){
        if(telemetrySocket!=ws)return;telemetrySocket=null;telemetry.socketOpen=false;renderTelemetry();
        if(visible){main.removeCallbacks(telemetryReconnect);main.postDelayed(telemetryReconnect,3000);}
    }
    private void disconnectTelemetry(){
        main.removeCallbacks(telemetryReconnect);WebSocket previous=telemetrySocket;telemetrySocket=null;telemetry.socketOpen=false;
        if(previous!=null)previous.close(1000,"page closed");
    }
    private void showDiagnostics(){
        TextView content=text(diagnostics.getText().toString(),13,Color.DKGRAY);content.setTextIsSelectable(true);content.setPadding(dp(22),dp(12),dp(22),dp(20));
        ScrollView rows=new ScrollView(this);rows.addView(content);
        new AlertDialog.Builder(this).setTitle("运行记录").setView(rows).setPositiveButton("关闭",null).show();
    }
    private Request.Builder authorize(Request.Builder request){String token=PlatformActivity.token(preferences,server);if(!token.isEmpty())request.header("Authorization","Bearer "+token);return request;}
    @Override protected void onActivityResult(int request,int result,android.content.Intent data){
        super.onActivityResult(request,result,data);
        if(request!=43||result!=RESULT_OK)return;
        disconnectTelemetry();cancelHistory();server=preferences.getString("server","https://voice.2811.top");device=preferences.getString("device","");localId=preferences.getString("local","");
        telemetry=new TelemetryState();lastRadarUptime=0;breathTrend.clear();heartTrend.clear();
        timeline.data(new PresenceTimeline.History(),null);historyRows.removeAllViews();historySelection.setText("");
        if(calls!=null)calls.reloadSettings();else pendingSettingsReload=true;
        refreshProfile();connectTelemetry();loadHistory();
    }
}
