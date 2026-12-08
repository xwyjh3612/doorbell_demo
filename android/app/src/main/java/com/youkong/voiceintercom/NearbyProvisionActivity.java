package com.youkong.voiceintercom;

import android.Manifest;
import android.app.*;
import android.bluetooth.*;
import android.bluetooth.le.*;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.res.ColorStateList;
import android.graphics.Color;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.location.LocationManager;
import android.os.*;
import android.provider.Settings;
import android.text.InputType;
import android.view.Gravity;
import android.view.View;
import android.view.WindowInsets;
import android.view.WindowManager;
import android.widget.*;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.KeyFactory;
import java.security.KeyPair;
import java.security.KeyPairGenerator;
import java.security.interfaces.ECPublicKey;
import java.security.spec.ECGenParameterSpec;
import java.security.spec.ECPoint;
import java.security.spec.ECPublicKeySpec;
import java.math.BigInteger;
import java.util.*;
import javax.crypto.*;
import javax.crypto.spec.*;

public final class NearbyProvisionActivity extends Activity {
    static final String WIFI="wifi-provisioning";
    private static final UUID SERVICE=UUID.fromString("82f86401-628e-4dd4-869d-1188951163f0");
    private static final UUID CONTROL=UUID.fromString("82f86402-628e-4dd4-869d-1188951163f0");
    private static final UUID WIFI_CONTROL=UUID.fromString("82f86404-628e-4dd4-869d-1188951163f0");
    private static final byte[] WIFI_LABEL="voice-wifi-button-v2".getBytes(StandardCharsets.US_ASCII);
    private static final int INK=0xff10273b, MUTED=0xff435e71, BG=0xffedf4f6, LINE=0xffcedce3, TEAL=0xff08675f;
    private final Handler ui=new Handler(Looper.getMainLooper());
    private final Set<String> seen=new HashSet<>();
    private BluetoothLeScanner scanner;
    private BluetoothGatt connection;
    private BluetoothGattCharacteristic config;
    private TextView status, stage, statusTitle, empty, deviceCount;
    private Button scanButton, closeButton, fixButton;
    private ProgressBar progress;
    private LinearLayout devices, deviceList;
    private byte[] setupKey;
    private byte[] wifiCredentials;
    private byte[] clientPoint, wifiPeerPoint;
    private KeyPair wifiKeys;
    private WifiSetupFlow wifiFlow;
    private BluetoothDevice wifiDevice;
    private boolean wifi;
    private String host, eligibleDevice, transaction;
    private BluetoothDevice selected;
    private boolean sent, scanning, writing;
    private int mtu, reconnects;
    private ScanCallback scanCallback;

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        wifi=getIntent().getBooleanExtra(WIFI,false);
        if(wifi){
            wifiFlow=new WifiSetupFlow(this,this::permissions,this::openWifiFallback,()->confirmExit(true),this::finish);
            wifiFlow.showSearch();return;
        }
        getWindow().setStatusBarColor(BG);
        getWindow().setNavigationBarColor(BG);
        getWindow().setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE);
        getWindow().getDecorView().setSystemUiVisibility(View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR|View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR);
        LinearLayout root=column();root.setBackgroundColor(BG);
        PageHeader.addTo(root,"修改设备服务器",true,this::onBackPressed);
        ScrollView scroll=new ScrollView(this);
        scroll.setFillViewport(true);
        scroll.setBackgroundColor(BG);
        LinearLayout form=column();
        form.setPadding(dp(20),dp(16),dp(20),dp(24));
        if(Build.VERSION.SDK_INT>=35) root.setOnApplyWindowInsetsListener((v,insets)->{
            android.graphics.Insets bars=insets.getInsets(WindowInsets.Type.systemBars()|WindowInsets.Type.displayCutout()|WindowInsets.Type.ime());
            root.setPadding(bars.left,bars.top,bars.right,bars.bottom);
            return insets;
        });
        scroll.addView(form);root.addView(scroll,new LinearLayout.LayoutParams(-1,0,1));setContentView(root);

        LinearLayout hero=column();hero.setPadding(dp(20),dp(18),dp(20),dp(20));
        GradientDrawable cover=new GradientDrawable(GradientDrawable.Orientation.TL_BR,new int[]{INK,0xff125b5c});
        cover.setCornerRadius(dp(20));hero.setBackground(cover);
        ImageView mark=new ImageView(this);mark.setImageResource(R.drawable.ic_bluetooth_setup);
        mark.setPadding(dp(10),dp(10),dp(10),dp(10));mark.setBackground(surface(0xff237775,12,0));
        hero.addView(mark,new LinearLayout.LayoutParams(dp(46),dp(46)));
        add(hero,text("在设备旁设置服务器地址，无需在系统蓝牙里配对。",15,0xffd4eded,false),10);
        add(form,hero,0);

        LinearLayout preparation=card();
        add(preparation,text("先让设备进入配置模式",17,INK,true),0);
        add(preparation,text("设备待机时，长按 A 键约 6 秒。配置窗口开放后，点击下方搜索。",14,MUTED,false),5);
        add(form,preparation,12);

        LinearLayout indicator=card();
        stage=text("01  搜索设备",13,TEAL,true);add(indicator,stage,0);
        statusTitle=text("准备搜索",19,INK,true);add(indicator,statusTitle,6);
        status=text("请把手机靠近要配置的设备。",14,MUTED,false);add(indicator,status,4);
        status.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        progress=new ProgressBar(this,null,android.R.attr.progressBarStyleHorizontal);
        progress.setIndeterminate(true);progress.setIndeterminateTintList(ColorStateList.valueOf(TEAL));
        progress.setVisibility(View.GONE);add(indicator,progress,6);
        fixButton=button("打开设置",false);fixButton.setVisibility(View.GONE);add(indicator,fixButton,8);
        add(form,indicator,12);

        scanButton=button("搜索附近设备",true);scanButton.setOnClickListener(v->permissions());add(form,scanButton,12);
        closeButton=button("停止等待",false);closeButton.setVisibility(View.GONE);closeButton.setOnClickListener(v->confirmExit(false));add(form,closeButton,7);

        deviceList=card();
        LinearLayout heading=new LinearLayout(this);heading.setGravity(Gravity.CENTER_VERTICAL);
        heading.addView(text("附近设备",17,INK,true),new LinearLayout.LayoutParams(0,-2,1));
        deviceCount=text("0 台",13,TEAL,true);heading.addView(deviceCount);add(deviceList,heading,0);
        empty=text("设备会以 VI- 开头显示。",14,MUTED,false);add(deviceList,empty,7);
        devices=column();add(deviceList,devices,0);add(form,deviceList,12);
    }

    private void openWifiFallback(){
        stopScan();wifiFlow.searchState("等待搜索","返回后可重新搜索附近设备。",false,!seen.isEmpty());
        startActivity(new Intent(this,WifiProvisionActivity.class)
                .putExtra(WifiProvisionActivity.DEVICE_ID,getIntent().getStringExtra(WifiProvisionActivity.DEVICE_ID)));
    }

    private int dp(float value){return Math.round(value*getResources().getDisplayMetrics().density);}
    private LinearLayout column(){LinearLayout v=new LinearLayout(this);v.setOrientation(LinearLayout.VERTICAL);return v;}
    private LinearLayout card(){LinearLayout v=column();v.setPadding(dp(16),dp(14),dp(16),dp(14));v.setBackground(surface(Color.WHITE,16,LINE));return v;}
    private void add(LinearLayout parent,View item,int margin){LinearLayout.LayoutParams p=new LinearLayout.LayoutParams(-1,-2);p.topMargin=dp(margin);parent.addView(item,p);}
    private GradientDrawable surface(int color,int radius,int border){GradientDrawable d=new GradientDrawable();d.setColor(color);d.setCornerRadius(dp(radius));if(border!=0)d.setStroke(dp(1),border);return d;}
    private TextView text(String value,int size,int color,boolean bold){TextView t=new TextView(this);t.setText(value);t.setTextSize(size);t.setTextColor(color);t.setLineSpacing(dp(2),1);if(bold)t.setTypeface(Typeface.DEFAULT,Typeface.BOLD);return t;}
    private Button button(String title,boolean main){Button b=new Button(this);b.setText(title);b.setAllCaps(false);b.setTextColor(main?Color.WHITE:TEAL);b.setTextSize(15);b.setMinHeight(dp(48));b.setMinimumHeight(dp(48));b.setPadding(dp(12),dp(8),dp(12),dp(8));b.setBackground(new RippleDrawable(ColorStateList.valueOf(0x34086a67),surface(main?TEAL:Color.WHITE,12,main?0:LINE),null));return b;}
    private void state(String step,String title,String body,boolean busy){
        if(wifi){wifiFlow.searchState(title,body,busy,!seen.isEmpty());return;}
        stage.setText(step);statusTitle.setText(title);status.setText(body);progress.setVisibility(busy?View.VISIBLE:View.GONE);fixButton.setVisibility(View.GONE);
    }
    private void readyAction(String caption,Runnable perform){if(wifi){wifiFlow.optionalAction(caption,perform);return;}fixButton.setText(caption);fixButton.setOnClickListener(v->perform.run());fixButton.setVisibility(View.VISIBLE);}
    private void busy(boolean busy){if(wifi)return;scanButton.setVisibility(busy?View.GONE:View.VISIBLE);closeButton.setVisibility(busy?View.VISIBLE:View.GONE);deviceList.setVisibility(busy?View.GONE:View.VISIBLE);}
    private void updateCount(){deviceCount.setText(seen.size()+" 台");empty.setVisibility(seen.isEmpty()?View.VISIBLE:View.GONE);}
    private void permissions(){
        if(connection!=null)return;
        String[] required=Build.VERSION.SDK_INT>=31?new String[]{Manifest.permission.BLUETOOTH_SCAN,Manifest.permission.BLUETOOTH_CONNECT}:new String[]{Manifest.permission.ACCESS_COARSE_LOCATION,Manifest.permission.ACCESS_FINE_LOCATION};
        for(String x:required)if(checkSelfPermission(x)!=PackageManager.PERMISSION_GRANTED){requestPermissions(required,20);return;}
        scan();
    }
    @Override public void onRequestPermissionsResult(int code,String[] names,int[] results){super.onRequestPermissionsResult(code,names,results);
        if(code==WifiFormMemory.READ_CURRENT_WIFI){if(wifiFlow!=null)wifiFlow.wifiPermissionResult();return;}
        if(code!=20||results.length==0)return;
        for(int i=0;i<results.length;i++)if(results[i]!=PackageManager.PERMISSION_GRANTED){
            state("01  搜索设备","请允许扫描权限",Build.VERSION.SDK_INT>=31?"允许「附近设备」后即可搜索。":"这款安卓系统需要定位权限才能搜索蓝牙设备。",false);
            if(!shouldShowRequestPermissionRationale(names[i]))readyAction("前往应用权限",()->startActivity(new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS,android.net.Uri.parse("package:"+getPackageName()))));
            return;
        }
        scan();
    }
    private ScanCallback newScan(){return new ScanCallback(){
        @Override public void onScanResult(int type,ScanResult item){ui.post(()->{
            if(scanCallback!=this||!scanning)return;
            ScanRecord sample=item.getScanRecord();
            if(sample==null||sample.getServiceUuids()==null||!sample.getServiceUuids().contains(new ParcelUuid(SERVICE)))return;
            String label=sample.getDeviceName();
            String address=item.getDevice().getAddress();
            if(wifi&&(label==null||!label.matches("VIW-[A-Za-z0-9_-]{1,6}")))return;
            if(!wifi&&label!=null&&label.startsWith("VIW-"))return;
            if(!seen.add(address))return;
            if(wifi){
                String suffix=label.substring(4);
                String current=getIntent().getStringExtra(WifiProvisionActivity.DEVICE_ID);
                wifiFlow.device(suffix,current!=null&&current.endsWith(suffix),()->chooseWifi(item.getDevice(),suffix));
                state("01  搜索设备","请选择设备","请核对设备编号末六位，再点选设备。",true);return;
            }
            final String name=label!=null&&label.matches("VI-[A-Za-z0-9_-]{1,6}")?label:"设备 · "+address.substring(Math.max(0,address.length()-5));
            Button entry=button("选择 "+name,false);
            entry.setGravity(Gravity.START|Gravity.CENTER_VERTICAL);entry.setOnClickListener(v->choose(item.getDevice(),name));add(devices,entry,8);updateCount();
            state("01  搜索设备","请选择要配置的设备","优先核对屏幕上的设备编号与机身编号末六位。",true);
        });}
        @Override public void onScanFailed(int code){ui.post(()->{if(scanCallback!=this)return;stopScan();state("01  搜索设备","搜索未能完成","请确认手机蓝牙已开启，再试一次。（"+code+"）",false);});}
    };}
    private void scan(){
        stopScan();closeLink();seen.clear();
        if(wifi)wifiFlow.clearDevices();else {devices.removeAllViews();busy(false);updateCount();}
        if(!getPackageManager().hasSystemFeature(PackageManager.FEATURE_BLUETOOTH_LE)){
            state("01  搜索设备","这台手机不支持蓝牙低功耗","请换一台支持 BLE 的安卓手机。",false);return;
        }
        BluetoothManager manager=getSystemService(BluetoothManager.class);
        BluetoothAdapter adapter=manager==null?null:manager.getAdapter();
        try{
            if(adapter==null||!adapter.isEnabled()||(scanner=adapter.getBluetoothLeScanner())==null){
                state("01  搜索设备","手机蓝牙未打开","打开蓝牙后，返回这里再次搜索。",false);
                readyAction("打开蓝牙设置",()->startActivity(new Intent(Settings.ACTION_BLUETOOTH_SETTINGS)));return;
            }
            if(Build.VERSION.SDK_INT<31&&!locationEnabled()){
                state("01  搜索设备","请打开系统定位","当前安卓版本需要打开系统定位才能发现附近的蓝牙设备。",false);
                readyAction("打开定位设置",()->startActivity(new Intent(Settings.ACTION_LOCATION_SOURCE_SETTINGS)));return;
            }
            // Read raw advertisements in Android; older controllers sometimes fail hardware UUID filtering.
            scanCallback=newScan();scanning=true;
            scanner.startScan(null,new ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build(),scanCallback);
            if(!wifi)scanButton.setEnabled(false);
            state("01  搜索设备","正在搜索附近设备…","手机靠近设备，保持此页面打开。",true);
            ui.postDelayed(scanTimeout,15000);
        }catch(SecurityException|IllegalStateException e){stopScan();state("01  搜索设备","无法开始扫描","检查手机蓝牙和权限后再试。",false);}
    }
    private boolean locationEnabled(){
        LocationManager location=getSystemService(LocationManager.class);
        if(location==null)return false;
        if(Build.VERSION.SDK_INT>=28)return location.isLocationEnabled();
        return location.isProviderEnabled(LocationManager.GPS_PROVIDER)||location.isProviderEnabled(LocationManager.NETWORK_PROVIDER);
    }
    private final Runnable scanTimeout=()->{stopScan();
        if(seen.isEmpty())state("01  搜索设备","未找到配置设备",wifi?"请确认这台设备刷的是 Wi-Fi 版固件，待机时长按 BOOT 约 6 秒，再靠近设备重新搜索。":"设备待机时长按 A 键约 6 秒，然后靠近设备重新搜索。",false);
        else state("01  搜索设备","请选择要配置的设备","优先核对屏幕上的设备编号与机身编号末六位。",false);
    };
    private void stopScan(){
        ui.removeCallbacks(scanTimeout);ScanCallback current=scanCallback;scanCallback=null;scanning=false;
        if(current!=null&&scanner!=null)try{scanner.stopScan(current);}catch(SecurityException|IllegalStateException ignored){}
        if(scanButton!=null)scanButton.setEnabled(true);
    }
    private void choose(BluetoothDevice device,String name){
        stopScan();closeLink();
        state("02  确认设置","已选择 "+name,"填写设备要连接的服务器。",false);
        LinearLayout form=column();form.setPadding(dp(22),dp(12),dp(22),dp(12));
        add(form,text("设备  ·  "+name,14,TEAL,true),0);
        add(form,text("服务器域名",15,INK,true),14);
        EditText address=new EditText(this);address.setSingleLine(true);address.setHint("输入域名");
        address.setInputType(InputType.TYPE_CLASS_TEXT|InputType.TYPE_TEXT_VARIATION_URI);
        address.setText(getSharedPreferences("intercom",MODE_PRIVATE).getString("last_broker_domain",""));add(form,address,0);
        add(form,text("只填写域名，无需 https:// 或端口。",13,MUTED,false),2);
        add(form,text("设备配置密钥",15,INK,true),14);
        EditText key=new EditText(this);key.setSingleLine(true);key.setHint("粘贴 64 位配置密钥");key.setInputType(InputType.TYPE_CLASS_TEXT|InputType.TYPE_TEXT_VARIATION_PASSWORD);add(form,key,0);
        add(form,text("向设备管理员获取。新服务器验证通过后才会保存。",13,MUTED,false),2);
        ScrollView scroll=new ScrollView(this);scroll.addView(form);
        AlertDialog d=new AlertDialog.Builder(this).setTitle("确认服务器设置").setView(scroll).setNegativeButton("取消",null).setPositiveButton("连接并验证",null).create();
        d.setOnShowListener(w->d.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v->{
            String value=address.getText().toString().trim().toLowerCase(Locale.ROOT),secret=key.getText().toString().trim().toLowerCase(Locale.ROOT);
            if(value.length()>63||!value.matches("(?=.*[a-z])[a-z0-9](?:[a-z0-9-]*[a-z0-9])?(?:\\.[a-z0-9](?:[a-z0-9-]*[a-z0-9])?)+")){address.setError("请输入域名，不带协议或端口");return;}
            if(!secret.matches("[0-9a-f]{64}")){key.setError("请核对设备配置密钥");return;}
            host=value;setupKey=unhex(secret);key.setText("");d.dismiss();
            selected=device;eligibleDevice=null;transaction=null;sent=writing=false;reconnects=0;
            busy(true);state("03  验证连接","正在连接设备…","正在确认设备身份。请保持手机靠近设备。",true);
            ui.postDelayed(linkTimeout,180000);connectSelected();
        }));d.show();
    }
    private String wifiSuffix;
    private void chooseWifi(BluetoothDevice device,String suffix){
        stopScan();closeLink();
        wifiDevice=device;wifiSuffix=suffix;
        wifiFlow.showForm(suffix,this::startWifi);
    }
    private void startWifi(String ssid,String password){
        byte[] name=ssid.getBytes(StandardCharsets.UTF_8),pass=password.getBytes(StandardCharsets.UTF_8);
        wifiCredentials=new byte[2+name.length+pass.length];wifiCredentials[0]=(byte)name.length;wifiCredentials[1]=(byte)pass.length;
        System.arraycopy(name,0,wifiCredentials,2,name.length);System.arraycopy(pass,0,wifiCredentials,2+name.length,pass.length);Arrays.fill(pass,(byte)0);
        selected=wifiDevice;sent=writing=false;
        wifiRunning(WifiSetupFlow.ConnectionStep.DEVICE);
        ui.postDelayed(linkTimeout,70000);connectSelected();
    }
    private void wifiRunning(WifiSetupFlow.ConnectionStep step){wifiFlow.running(wifiSuffix,step,()->confirmExit(false));}
    private void wifiSearch(){stopScan();closeLink();wifiDevice=null;seen.clear();wifiFlow.showSearch();}
    private final Runnable reconnect=()->{if(selected!=null&&setupKey!=null)connectSelected();};
    private void connectSelected(){
        mtu=23;
        try{connection=selected.connectGatt(this,false,callback,BluetoothDevice.TRANSPORT_LE);if(connection==null)fail("未能建立蓝牙连接，请重新搜索设备。");}
        catch(SecurityException e){fail("蓝牙权限未开启，请检查手机设置。");}
    }
    private final BluetoothGattCallback callback=new BluetoothGattCallback(){
        @Override public void onConnectionStateChange(BluetoothGatt g,int code,int state){ui.post(()->{
            if(g!=connection)return;
            if(code==BluetoothGatt.GATT_SUCCESS&&state==BluetoothProfile.STATE_CONNECTED){
                try{if(!g.requestMtu(185))g.discoverServices();}catch(SecurityException e){fail("附近设备权限已关闭");}
            }
            else {
                releaseGatt();
                if(wifi){fail(sent||writing?"蓝牙已断开。请先查看设备是否在线，再决定是否重试。":"蓝牙已断开，请靠近设备后重试。");return;}
                if(++reconnects>2){fail(sent||writing?"蓝牙已断开，暂时无法确认是否生效。":"蓝牙连接失败，请靠近设备重试。");return;}
                state("03  验证连接","正在重新连接…",sent||writing?"重新连接后会继续读取这次设置的结果。":"保持手机靠近设备。",true);
                ui.postDelayed(reconnect,1200);
            }
        });}
        @Override public void onMtuChanged(BluetoothGatt g,int value,int code){ui.post(()->{if(g==connection){if(code==BluetoothGatt.GATT_SUCCESS)mtu=value;
            try{g.discoverServices();}catch(SecurityException e){fail("附近设备权限已关闭");}}});}
        @Override public void onServicesDiscovered(BluetoothGatt g,int code){ui.post(()->{
            if(g!=connection)return;BluetoothGattService s=g.getService(SERVICE);
            config=s==null?null:s.getCharacteristic(wifi?WIFI_CONTROL:CONTROL);
            if(code!=BluetoothGatt.GATT_SUCCESS||config==null||mtu<(wifi?118:180)){
                fail(wifi&&config==null?"设备固件还不支持蓝牙配网。可改用设备热点配网，或更新设备固件。":"无法读取配置服务，请靠近设备后重试。");return;
            }
            poll.run();
        });}
        @Override public void onCharacteristicRead(BluetoothGatt g,BluetoothGattCharacteristic c,int code){byte[] data=c.getValue();received(g,data,code);}
        @Override public void onCharacteristicRead(BluetoothGatt g,BluetoothGattCharacteristic c,byte[] data,int code){received(g,data,code);}
        @Override public void onCharacteristicWrite(BluetoothGatt g,BluetoothGattCharacteristic c,int code){ui.post(()->{
            if(g!=connection)return;if(code!=BluetoothGatt.GATT_SUCCESS){fail(wifi?"设备未接受本次连接。请确认配网窗口仍开着，设备没有正在通话。":"设备没有接受设置，请重新检查密钥和配置窗口");return;}
            if(wifi&&!writing){ui.postDelayed(poll,250);return;}
            sent=true;writing=false;
            if(wifi)wifiRunning(WifiSetupFlow.ConnectionStep.ROUTER);else verifyStatus();
            ui.postDelayed(poll,1000);
        });}
    };
    private void received(BluetoothGatt g,byte[] data,int code){final byte[] copy=data==null?null:data.clone();ui.post(()->{
        if(g!=connection)return;
        if(code!=BluetoothGatt.GATT_SUCCESS||copy==null){fail("读取设备状态失败");return;}
        try{
            if(wifi){receivedWifi(g,copy);return;}
            String[] v=new String(copy,StandardCharsets.US_ASCII).split("\\|",-1);
            if(v.length!=5||!v[1].matches("[A-Za-z0-9_-]{1,32}")||!v[2].matches("[0-9a-f]{32}")||!v[3].matches("(?:[0-9a-f]{32})?")||!v[4].matches("[0-9a-f]{64}"))throw new IllegalArgumentException();
            String proof="local|"+v[0]+"|"+v[1]+"|"+v[2]+"|"+v[3];
            Mac mac=Mac.getInstance("HmacSHA256");mac.init(new SecretKeySpec(setupKey,"HmacSHA256"));
            if(!MessageDigest.isEqual(mac.doFinal(proof.getBytes(StandardCharsets.US_ASCII)),unhex(v[4]))||eligibleDevice!=null&&!eligibleDevice.equals(v[1])){fail("设备身份验证失败，请核对机身密钥");return;}
            eligibleDevice=v[1];
            if(!sent&&!writing){
                if(v[0].equals("checking")||v[0].equals("rollback")){fail("设备正在处理上一项配置，请稍后再试。");return;}
                Cipher aes=Cipher.getInstance("AES/GCM/NoPadding");
                aes.init(Cipher.ENCRYPT_MODE,new SecretKeySpec(setupKey,"AES"),new GCMParameterSpec(128,unhex(v[2].substring(0,24))));
                aes.updateAAD(("configure|"+v[1]+"|"+v[2]).getBytes(StandardCharsets.US_ASCII));
                byte[] wire=hex(aes.doFinal(host.getBytes(StandardCharsets.US_ASCII))).getBytes(StandardCharsets.US_ASCII);
                transaction=v[2];
                config.setWriteType(BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);config.setValue(wire);
                writing=true;if(!g.writeCharacteristic(config))fail("无法发出设置，请重试");return;
            }
            if(!v[3].equals(transaction)){fail("设备回复不属于本次设置，请重新连接");return;}
            if(v[0].equals("saved")){
                getSharedPreferences("intercom",MODE_PRIVATE).edit().putString("last_broker_domain",host).apply();
                finishStatus("设置完成", "已连接并保存 "+host+"。设备会自动关闭配置蓝牙。");
            }else if(v[0].equals("restored"))finishStatus("已恢复原服务器", "新服务器验证失败，设备已重新连接原服务器。");
            else if(v[0].equals("storage_error"))finishStatus("未保存服务器地址", "设备没能保存新地址，保留了原设置。");
            else if(v[0].equals("checking")||v[0].equals("rollback")){
                sent=true;writing=false;
                if(v[0].equals("rollback"))state("03  验证连接","正在恢复原服务器…","新地址未通过验证，请等待设备重新连接。",true);
                else verifyStatus();
                ui.postDelayed(poll,1000);
            }else fail("无法识别设备返回的配置状态。");
        }catch(SecurityException e){fail("附近设备权限已关闭");}catch(Exception e){fail("无法验证设备的配置响应");}
    });}
    private void receivedWifi(BluetoothGatt g,byte[] data)throws Exception {
        if(data.length<2||data[0]!=2)throw new IllegalArgumentException();
        int phase=data[1];
        if(phase==0&&wifiKeys==null&&setupKey==null){
            String identity=new String(data,2,data.length-2,StandardCharsets.US_ASCII);
            if(!identity.matches("[A-Za-z0-9_-]{1,63}")||!identity.endsWith(wifiSuffix)){fail("连接的设备编号与所选设备不一致。");return;}
            KeyPairGenerator generator=KeyPairGenerator.getInstance("EC");generator.initialize(new ECGenParameterSpec("secp256r1"));
            wifiKeys=generator.generateKeyPair();ECPublicKey pub=(ECPublicKey)wifiKeys.getPublic();
            clientPoint=new byte[65];clientPoint[0]=4;pointPart(pub.getW().getAffineX(),clientPoint,1);pointPart(pub.getW().getAffineY(),clientPoint,33);
            byte[] hello=new byte[66];hello[0]=1;System.arraycopy(clientPoint,0,hello,1,65);sendWifi(g,hello);return;
        }
        if(data.length!=111||data[2]!=4)throw new IllegalArgumentException();
        byte[] peer=Arrays.copyOfRange(data,2,67);
        if(setupKey==null){
            if(wifiKeys==null)throw new IllegalArgumentException();
            ECPoint point=new ECPoint(new BigInteger(1,Arrays.copyOfRange(peer,1,33)),new BigInteger(1,Arrays.copyOfRange(peer,33,65)));
            KeyAgreement exchange=KeyAgreement.getInstance("ECDH");exchange.init(wifiKeys.getPrivate());
            exchange.doPhase(KeyFactory.getInstance("EC").generatePublic(new ECPublicKeySpec(point,((ECPublicKey)wifiKeys.getPublic()).getParams())),true);
            byte[] salt=new byte[130];System.arraycopy(clientPoint,0,salt,0,65);System.arraycopy(peer,0,salt,65,65);
            byte[] shared=exchange.generateSecret(),prk;
            try{prk=hmac(salt,shared);}finally{Arrays.fill(shared,(byte)0);}
            byte[] info=Arrays.copyOf(WIFI_LABEL,WIFI_LABEL.length+1);info[info.length-1]=1;
            try{setupKey=hmac(prk,info);}finally{Arrays.fill(prk,(byte)0);}
            wifiPeerPoint=peer;wifiKeys=null;clientPoint=null;
        }
        if(!Arrays.equals(wifiPeerPoint,peer)||!MessageDigest.isEqual(hmac(setupKey,Arrays.copyOf(data,79)),Arrays.copyOfRange(data,79,111)))throw new IllegalArgumentException();
        switch(phase){
            case 1:
                wifiResult("设备需要升级","当前固件还不支持直接配网。请更新设备固件，或改用设备热点配网。",false);break;
            case 2:
                if(sent||writing||wifiCredentials==null)throw new IllegalArgumentException();
                Cipher aes=Cipher.getInstance("AES/GCM/NoPadding");
                aes.init(Cipher.ENCRYPT_MODE,new SecretKeySpec(setupKey,"AES"),new GCMParameterSpec(128,Arrays.copyOfRange(data,67,79)));
                aes.updateAAD(WIFI_LABEL);
                byte[] payload=aes.doFinal(wifiCredentials),packet=new byte[1+payload.length];packet[0]=2;
                System.arraycopy(payload,0,packet,1,payload.length);Arrays.fill(wifiCredentials,(byte)0);wifiCredentials=null;
                writing=true;wifiRunning(WifiSetupFlow.ConnectionStep.SENDING);sendWifi(g,packet);break;
            case 3:ui.postDelayed(poll,750);break;
            case 4:wifiResult("Wi-Fi 已保存","返回语音对讲，等设备显示在线就可以呼叫。",true);break;
            case 5:wifiResult("未能连上路由器","请核对 Wi-Fi 名称和密码，并确认路由器启用了 2.4 GHz。",false);break;
            case 6:wifiResult("未能保存 Wi-Fi","设备已保留原来的设置。请稍后重试。",false);break;
            case 7:wifiResult("蓝牙配网已超时","请保持手机靠近设备，并重新提交 Wi-Fi 设置。",false);break;
            default:throw new IllegalArgumentException();
        }
    }
    private static void pointPart(BigInteger n,byte[] bytes,int offset){byte[] value=n.toByteArray();int length=Math.min(32,value.length);System.arraycopy(value,value.length-length,bytes,offset+32-length,length);}
    private static byte[] hmac(byte[] secret,byte[] message)throws Exception{Mac m=Mac.getInstance("HmacSHA256");m.init(new SecretKeySpec(secret,"HmacSHA256"));return m.doFinal(message);}
    private void sendWifi(BluetoothGatt g,byte[] packet){
        config.setWriteType(BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);config.setValue(packet);
        try{if(!g.writeCharacteristic(config))fail("未能发送请求，请靠近设备后重试。");}
        catch(SecurityException e){fail("附近设备权限已关闭，请在手机设置中开启。");}
    }
    private final Runnable poll=()->{try{if(connection!=null&&config!=null&&!connection.readCharacteristic(config))fail("无法读取设备状态");}
        catch(SecurityException e){fail("附近设备权限已关闭");}};
    private final Runnable linkTimeout=()->fail("等待设备结果超时，暂时无法确认设置是否生效。");
    private void verifyStatus(){
        state("03  验证连接","设备正在验证新服务器…","保持设备上电。验证通过后，设备才会保存新地址。",true);
    }
    private void wifiResult(String title,String body,boolean success){
        closeLink();BluetoothDevice retry=wifiDevice;String suffix=wifiSuffix;
        wifiFlow.result(suffix,title,body,success,retry==null?null:()->chooseWifi(retry,suffix),this::wifiSearch);
    }
    private void finishStatus(String title,String body){
        closeLink();busy(false);deviceList.setVisibility(View.GONE);scanButton.setText("重新搜索设备");
        state("配置结果",title,body,false);
    }
    private void fail(String why){if(wifi)wifiResult("配网未完成",why,false);else finishStatus("未能完成配置",why);}
    private void releaseGatt(){
        ui.removeCallbacks(poll);BluetoothGatt old=connection;connection=null;config=null;
        if(old!=null)try{old.close();}catch(SecurityException ignored){}
    }
    private void closeLink(){
        releaseGatt();ui.removeCallbacks(reconnect);ui.removeCallbacks(linkTimeout);selected=null;
        if(setupKey!=null){Arrays.fill(setupKey,(byte)0);setupKey=null;}
        if(wifiCredentials!=null){Arrays.fill(wifiCredentials,(byte)0);wifiCredentials=null;}
        wifiKeys=null;clientPoint=wifiPeerPoint=null;
    }
    private void confirmExit(boolean leave){
        if(wifi&&selected==null){if(leave&&wifiFlow.editing())wifiSearch();else if(leave)finish();return;}
        if(!wifi&&setupKey==null){if(leave)finish();return;}
        new AlertDialog.Builder(this).setTitle("停止等待？").setMessage(sent||writing?"设置已发给设备，退出后设备仍会完成验证。":"将断开和设备的蓝牙连接。").setNegativeButton("继续等待",null)
            .setPositiveButton("停止等待",(dialog,which)->{String detail=sent||writing?"设备可能仍在连接，请稍后查看。":"可以重新搜索设备再试。";
                if(wifi)wifiResult("已停止等待",detail,false);else finishStatus("已停止等待",detail);if(leave)finish();}).show();
    }
    @Override public void onBackPressed(){confirmExit(true);}
    private static byte[] unhex(String s){byte[] out=new byte[s.length()/2];for(int i=0;i<out.length;i++)out[i]=(byte)Integer.parseInt(s.substring(i*2,i*2+2),16);return out;}
    private static String hex(byte[] data){char[] out=new char[data.length*2];String table="0123456789abcdef";for(int i=0;i<data.length;i++){out[2*i]=table.charAt(data[i]>>>4&15);out[2*i+1]=table.charAt(data[i]&15);}return new String(out);}
    @Override public void onDestroy(){stopScan();closeLink();super.onDestroy();}
}
