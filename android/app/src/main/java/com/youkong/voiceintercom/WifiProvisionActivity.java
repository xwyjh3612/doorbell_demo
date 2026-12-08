package com.youkong.voiceintercom;

import android.app.Activity;
import android.content.ActivityNotFoundException;
import android.content.Intent;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.net.ConnectivityManager;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.wifi.WifiInfo;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.Settings;
import android.text.InputType;
import android.text.method.HideReturnsTransformationMethod;
import android.text.method.PasswordTransformationMethod;
import android.view.Gravity;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.view.inputmethod.InputMethodManager;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.Proxy;
import java.net.URL;
import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

public final class WifiProvisionActivity extends Activity {
    static final String DEVICE_ID = "device-id";
    private static final String ADDRESS = "192.168.4.1", PREFIX = "VI-Setup-";
    // The same firmware serves the fallback browser form; its per-session token is required by /join.
    private static final Pattern FORM_TOKEN = Pattern.compile("const token='([0-9a-f]{24})';");
    private static final int INK=0xff10273b, MUTED=0xff435e71, BG=0xffedf4f6, LINE=0xffcedce3, TEAL=0xff08675f;
    private static final int WARNING=0xff9a4327;
    private final ExecutorService io = Executors.newSingleThreadExecutor();
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final Runnable refresh = this::verifyHotspot;
    private TextView stage, title, detail;
    private LinearLayout form;
    private EditText ssid, password;
    private WifiFormMemory memory;
    private Button connect, check, settings;
    private ProgressBar progress;
    private boolean active, checking, finished;
    private long pendingUntil;

    @Override protected void onCreate(Bundle state) {
        super.onCreate(state);
        pendingUntil=state==null?0:state.getLong("until");
        finished=state!=null&&state.getBoolean("saved");
        getWindow().setStatusBarColor(BG);
        getWindow().setNavigationBarColor(BG);
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR|View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR);
        getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);
        LinearLayout root=column();root.setBackgroundColor(BG);
        PageHeader.addTo(root,"设备热点配网",true,this::finish);
        ScrollView scroll=new ScrollView(this);
        scroll.setFillViewport(true);scroll.setBackgroundColor(BG);
        LinearLayout content=column();content.setPadding(dp(20),dp(16),dp(20),dp(24));
        content.setFocusableInTouchMode(true);
        if(Build.VERSION.SDK_INT>=35) root.setOnApplyWindowInsetsListener((v,insets)->{
            android.graphics.Insets bars=insets.getInsets(WindowInsets.Type.systemBars()|WindowInsets.Type.displayCutout()|WindowInsets.Type.ime());
            root.setPadding(bars.left,bars.top,bars.right,bars.bottom);
            return insets;
        });
        scroll.addView(content);root.addView(scroll,new LinearLayout.LayoutParams(-1,0,1));setContentView(root);

        LinearLayout preparation=card();
        add(preparation,text("01  连接设备热点",17,INK,true),0);
        String id=getIntent().getStringExtra(DEVICE_ID);
        String hotspot=id!=null&&id.matches("[A-Za-z0-9_-]{1,63}")?PREFIX+id.substring(Math.max(0,id.length()-6)):"VI-Setup-…";
        TextView network=text(hotspot,16,TEAL,true); network.setTextIsSelectable(true);add(preparation,network,7);
        add(preparation,text("热点名称以设备号末六位结尾。热点密码见设备配置卡；开发板可从串口查看。手机提示「无互联网」时，请保持连接。",14,MUTED,false),5);
        settings=button("打开手机 Wi-Fi 设置",false);settings.setOnClickListener(v->openWifiSettings());add(preparation,settings,12);
        add(content,preparation,0);

        form=card();add(form,text("02  填写路由器信息",17,INK,true),0);
        add(form,text("请选择 2.4 GHz Wi-Fi。密码只会发送到设备。",14,MUTED,false),4);
        ssid=input("Wi-Fi 名称",false);add(form,ssid,9);
        password=input("Wi-Fi 密码（开放网络可留空）",true);add(form,password,5);
        CheckBox reveal=new CheckBox(this);reveal.setText("显示密码");reveal.setTextColor(MUTED);
        reveal.setButtonTintList(ColorStateList.valueOf(TEAL));reveal.setMinimumHeight(dp(48));
        reveal.setOnCheckedChangeListener((view,visible)->{
            password.setTransformationMethod(visible?HideReturnsTransformationMethod.getInstance():PasswordTransformationMethod.getInstance());
            password.setSelection(password.length());
        });add(form,reveal,0);
        memory=new WifiFormMemory(this,form,ssid,ssid,password,button("读取手机当前 Wi-Fi",false),button("忘记已保存的密码",false),"",TEAL);
        connect=button("连接路由器",true);connect.setOnClickListener(v->submit());add(form,connect,4);

        LinearLayout status=card();
        stage=text("设备连接",13,TEAL,true);add(status,stage,0);
        title=text("等待连接设备热点",18,INK,true);add(status,title,4);
        detail=text("连好热点后回到这个页面。",14,MUTED,false);
        status.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);add(status,detail,4);
        progress=new ProgressBar(this,null,android.R.attr.progressBarStyleHorizontal);
        progress.setIndeterminate(true);progress.setIndeterminateTintList(ColorStateList.valueOf(TEAL));progress.setVisibility(View.GONE);add(status,progress,7);
        check=button("重新检测设备",false);check.setOnClickListener(v->verifyHotspot());add(status,check,7);
        add(content,status,12);add(content,form,12);
        add(content,text("找不到热点？首次开机会自动打开。已配置过的开发板，请在待机时长按 BOOT 约 6 秒。热点通常开放 5 分钟。",13,MUTED,false),12);
        form.setVisibility(View.GONE);
    }

    @Override protected void onResume(){super.onResume();active=true;if(finished)showSaved();else verifyHotspot();}
    @Override protected void onPause(){active=false;ui.removeCallbacks(refresh);super.onPause();}
    @Override protected void onDestroy(){ui.removeCallbacksAndMessages(null);io.shutdownNow();super.onDestroy();}
    @Override protected void onSaveInstanceState(Bundle state){super.onSaveInstanceState(state);state.putLong("until",pendingUntil);state.putBoolean("saved",finished);}
    @Override public void onRequestPermissionsResult(int code,String[] names,int[] results){
        super.onRequestPermissionsResult(code,names,results);
        if(code==WifiFormMemory.READ_CURRENT_WIFI)memory.permissionResult();
    }

    private void openWifiSettings() {
        try { startActivity(new Intent(Settings.ACTION_WIFI_SETTINGS)); }
        catch(ActivityNotFoundException | SecurityException ignored) {
            Toast.makeText(this,"请手动打开手机的 Wi-Fi 设置",Toast.LENGTH_LONG).show();
        }
    }

    private void verifyHotspot() {
        if(!active||checking||finished)return;
        ui.removeCallbacks(refresh);
        checking=true;
        final boolean pending=pendingUntil!=0;
        if(!pending) state("设备连接","正在检测热点…","正在确认手机能否连接到配网设备。",true,false,false);
        io.execute(()->{
            String result="offline";
            try {
                Network link=setupNetwork();
                if(link!=null&&(pending||readToken(link)!=null))result=request(link,"/status",null);
            } catch(IOException | SecurityException ignored) { }
            String outcome=result;
            ui.post(()->{checking=false;if(!isDestroyed()&&!isFinishing())apply(outcome);});
        });
    }

    private void submit() {
        if(checking||pendingUntil!=0||finished)return;
        String name=ssid.getText().toString(), secret=password.getText().toString();
        if(name.isEmpty()||name.getBytes(StandardCharsets.UTF_8).length>32){ssid.setError("请输入 1–32 字节的 Wi-Fi 名称");ssid.requestFocus();return;}
        int length=secret.getBytes(StandardCharsets.UTF_8).length;
        if(length!=0&&(length<8||length>64||(length==64&&!secret.matches("[0-9a-fA-F]{64}")))){
            password.setError("请输入 8–63 字节的密码，或 64 位十六进制密钥");password.requestFocus();return;
        }
        memory.submitted(name,secret);
        getSystemService(InputMethodManager.class).hideSoftInputFromWindow(password.getWindowToken(),0);
        checking=true;
        pendingUntil=SystemClock.elapsedRealtime()+35000;
        state("正在配网","正在发送设置…","请保持手机连接设备热点。",true,true,false);
        io.execute(()->{
            String result="offline";
            try {
                Network link=setupNetwork();String token=link==null?null:readToken(link);
                if(token!=null) {
                    result="uncertain";
                    result=request(link,"/join","ssid="+encode(name)+"&password="+encode(secret)+"&token="+token);
                }
            } catch(IOException | SecurityException ignored) { }
            String outcome=result;
            ui.post(()->{
                checking=false;
                if(isDestroyed()||isFinishing())return;
                if(!("trying".equals(outcome)||"uncertain".equals(outcome)))pendingUntil=0;
                apply(outcome);
            });
        });
    }

    private void apply(String result) {
        if("saved".equals(result)){showSaved();return;}
        if("trying".equals(result)&&pendingUntil==0)pendingUntil=SystemClock.elapsedRealtime()+35000;
        if("failed".equals(result)||"storage".equals(result)) {
            pendingUntil=0;
            boolean storage="storage".equals(result);
            state("需要重试",storage?"设备未能保存 Wi-Fi":"设备没连上路由器",
                    storage?"请重新提交。如果仍然失败，重启设备后再配网。":"核对名称和密码，确认路由器开启了 2.4 GHz，然后再试一次。",false,true,true);
        } else if("busy".equals(result)||"invalid".equals(result)) {
            pendingUntil=0;
            state("需要重试","busy".equals(result)?"设备正在忙":"设备未接受这次设置",
                    "busy".equals(result)?"请结束设备上的通话或升级，然后重试。":"请检查 Wi-Fi 名称和密码后重新提交。",false,true,true);
        } else if(pendingUntil!=0&&SystemClock.elapsedRealtime()<pendingUntil) {
            state("正在配网","正在等待设备确认","设备正在连接路由器，请保持手机连接设备热点。",true,true,false);
            if(active)ui.postDelayed(refresh,850);
        } else if(pendingUntil!=0) {
            pendingUntil=0;
            state("结果待确认","未收到设备确认","如果热点已关闭，请让手机回到原来的网络，再到首页查看设备是否在线。设备仍不在线时，可重新打开热点再试。",false,false,true);
        } else if("ready".equals(result)) {
            state("热点已连接","可以填写路由器信息","设备已准备好。请填写下方的 2.4 GHz Wi-Fi 信息。",false,true,false);
        } else {
            state("设备连接","还没连接到设备热点","在手机 Wi-Fi 设置中连接 VI-Setup- 开头的热点，确认保持连接，再回来检测。",false,false,false);
        }
    }

    private void showSaved() {
        finished=true;pendingUntil=0;
        password.setText("");
        state("03  完成","设备已保存 Wi-Fi","设备热点即将关闭。手机恢复原网络后，返回首页；设备显示在线即可发起对讲。",false,false,false);
        check.setVisibility(View.VISIBLE);check.setText("返回语音对讲");check.setOnClickListener(v->finish());
        settings.setText("检查手机网络");
    }

    private Network setupNetwork() {
        ConnectivityManager manager=getSystemService(ConnectivityManager.class);
        for(Network network:manager.getAllNetworks()) {
            NetworkCapabilities caps=manager.getNetworkCapabilities(network);
            if(caps==null||!caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI)
                    ||caps.hasCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED))continue;
            if(Build.VERSION.SDK_INT>=29&&caps.getTransportInfo() instanceof WifiInfo) {
                String name=((WifiInfo)caps.getTransportInfo()).getSSID();
                if(name!=null&&!"<unknown ssid>".equals(name)&&!name.replace("\"","").startsWith(PREFIX))continue;
            }
            LinkProperties props=manager.getLinkProperties(network);
            if(props!=null&&props.getRoutes().stream().anyMatch(route->route.isDefaultRoute()&&route.getGateway()!=null
                    &&ADDRESS.equals(route.getGateway().getHostAddress())))return network;
        }
        return null;
    }

    private static String readToken(Network link)throws IOException {
        String page=request(link,"/",null);
        if(!page.contains("语音对讲 · Wi-Fi 配网"))return null;
        Matcher token=FORM_TOKEN.matcher(page);return token.find()?token.group(1):null;
    }

    private static String encode(String value)throws IOException{return URLEncoder.encode(value,"UTF-8");}

    private static String request(Network link,String path,String form)throws IOException {
        HttpURLConnection connection=(HttpURLConnection)link.openConnection(new URL("http://"+ADDRESS+path),Proxy.NO_PROXY);
        try {
            connection.setConnectTimeout(2200);connection.setReadTimeout(2500);connection.setInstanceFollowRedirects(false);
            connection.setUseCaches(false);
            if(form!=null) {
                byte[] body=form.getBytes(StandardCharsets.US_ASCII);
                connection.setRequestMethod("POST");connection.setDoOutput(true);connection.setFixedLengthStreamingMode(body.length);
                connection.setRequestProperty("Content-Type","application/x-www-form-urlencoded");
                try(OutputStream stream=connection.getOutputStream()){stream.write(body);}
            }
            int response=connection.getResponseCode();
            if(form!=null&&response==503)return "busy";
            if(form!=null&&response==400)return "invalid";
            if(response!=200)throw new IOException("Unexpected response");
            try(InputStream in=connection.getInputStream();ByteArrayOutputStream out=new ByteArrayOutputStream()) {
                byte[] buffer=new byte[1024];int size;
                while((size=in.read(buffer))!=-1){if(out.size()+size>8192)throw new IOException("Response too large");out.write(buffer,0,size);}
                return out.toString("UTF-8");
            }
        } finally { connection.disconnect(); }
    }

    private void state(String step,String heading,String help,boolean working,boolean showForm,boolean error) {
        stage.setText(step);stage.setTextColor(error?WARNING:TEAL);title.setText(heading);detail.setText(help);
        progress.setVisibility(working?View.VISIBLE:View.GONE);form.setVisibility(showForm?View.VISIBLE:View.GONE);
        check.setVisibility(working||showForm?View.GONE:View.VISIBLE);settings.setEnabled(!working||pendingUntil==0);
        ssid.setEnabled(!working);password.setEnabled(!working);connect.setEnabled(!working);
        memory.setEnabled(!working);
    }
    private int dp(float value){return Math.round(value*getResources().getDisplayMetrics().density);}
    private LinearLayout column(){LinearLayout view=new LinearLayout(this);view.setOrientation(LinearLayout.VERTICAL);return view;}
    private LinearLayout card(){LinearLayout view=column();view.setPadding(dp(16),dp(14),dp(16),dp(14));view.setBackground(surface(Color.WHITE,16,LINE));return view;}
    private void add(LinearLayout parent,View item,int gap){LinearLayout.LayoutParams p=new LinearLayout.LayoutParams(-1,-2);p.topMargin=dp(gap);parent.addView(item,p);}
    private GradientDrawable surface(int color,int radius,int line){GradientDrawable d=new GradientDrawable();d.setColor(color);d.setCornerRadius(dp(radius));if(line!=0)d.setStroke(dp(1),line);return d;}
    private TextView text(String content,int size,int color,boolean bold){TextView view=new TextView(this);view.setText(content);view.setTextSize(size);view.setTextColor(color);view.setLineSpacing(dp(3),1);if(bold)view.setTypeface(Typeface.DEFAULT,Typeface.BOLD);return view;}
    private EditText input(String hint,boolean secure){EditText v=new EditText(this);v.setSingleLine(true);v.setHint(hint);v.setTextSize(16);v.setTextColor(INK);v.setHintTextColor(MUTED);v.setMinHeight(dp(52));v.setPadding(dp(12),dp(8),dp(12),dp(8));v.setBackground(surface(BG,10,LINE));v.setInputType(InputType.TYPE_CLASS_TEXT|(secure?InputType.TYPE_TEXT_VARIATION_PASSWORD:InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS));return v;}
    private Button button(String label,boolean primary){Button b=new Button(this);b.setText(label);b.setAllCaps(false);b.setTextSize(15);b.setTextColor(primary?Color.WHITE:TEAL);b.setMinHeight(dp(48));b.setMinimumHeight(dp(48));b.setPadding(dp(14),dp(8),dp(14),dp(8));b.setBackground(new RippleDrawable(ColorStateList.valueOf(0x3308675f),surface(primary?TEAL:Color.WHITE,12,primary?0:LINE),null));return b;}
}
