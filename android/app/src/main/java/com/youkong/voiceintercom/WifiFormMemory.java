package com.youkong.voiceintercom;

import android.Manifest;
import android.app.Activity;
import android.content.Context;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.content.res.ColorStateList;
import android.net.wifi.WifiInfo;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.security.keystore.KeyGenParameterSpec;
import android.security.keystore.KeyProperties;
import android.text.Editable;
import android.text.TextWatcher;
import android.util.Base64;
import android.view.View;
import android.view.inputmethod.EditorInfo;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.Toast;
import java.nio.charset.StandardCharsets;
import java.security.KeyStore;
import javax.crypto.Cipher;
import javax.crypto.KeyGenerator;
import javax.crypto.SecretKey;
import javax.crypto.spec.GCMParameterSpec;

/** Current network suggestion and optional encrypted device-local password storage. */
final class WifiFormMemory {
    static final int READ_CURRENT_WIFI = 24;
    private static final String KEY_ALIAS = "intercom.wifi.password.v1";
    private static final String STORE = "wifi_setup_local", NETWORK = "ssid", IV = "iv", SECRET = "ciphertext";
    private final Activity activity;
    private final EditText ssid, password;
    private final CheckBox remember;
    private final Button forget, useCurrent;
    private final SharedPreferences prefs;
    private String recalled = "";
    private boolean requesting, requested;

    WifiFormMemory(Activity activity, LinearLayout card, EditText ssid, View afterName, EditText password,
            Button useCurrent, Button forget, String draft, int accent) {
        this.activity=activity;this.ssid=ssid;this.password=password;this.forget=forget;this.useCurrent=useCurrent;
        prefs=activity.getSharedPreferences(STORE,Context.MODE_PRIVATE);
        password.setSaveEnabled(false);
        password.setImeOptions(password.getImeOptions() | EditorInfo.IME_FLAG_NO_PERSONALIZED_LEARNING);
        if(Build.VERSION.SDK_INT>=26)password.setImportantForAutofill(View.IMPORTANT_FOR_AUTOFILL_NO);
        remember=new CheckBox(activity);
        remember.setText("记住密码（仅本机）");remember.setTextSize(14);remember.setTextColor(accent);
        remember.setButtonTintList(ColorStateList.valueOf(accent));
        remember.setMinHeight(Math.round(48*activity.getResources().getDisplayMetrics().density));
        card.addView(remember,new LinearLayout.LayoutParams(-1,-2));
        card.addView(forget,new LinearLayout.LayoutParams(-1,-2));
        card.addView(useCurrent,card.indexOfChild(afterName)+1,new LinearLayout.LayoutParams(-1,-2));
        forget.setOnClickListener(v->{
            String saved=recordedNetwork();
            if(saved.equals(ssid.getText().toString()))password.setText("");
            forgetSaved();
        });
        useCurrent.setOnClickListener(v->suggestCurrent());
        String current=currentSsid(activity);
        ssid.setText(!draft.isEmpty()?draft:!current.isEmpty()?current:recordedNetwork());
        useCurrent.setVisibility(current.isEmpty()||!draft.isEmpty()&&!current.equals(draft)?View.VISIBLE:View.GONE);
        fillSaved();
        ssid.addTextChangedListener(new TextWatcher(){
            @Override public void beforeTextChanged(CharSequence s,int start,int count,int after){}
            @Override public void onTextChanged(CharSequence s,int start,int before,int count){}
            @Override public void afterTextChanged(Editable text){fillSaved();}
        });
    }

    private String recordedNetwork(){return prefs.getString(NETWORK,"");}

    private void forgetSaved(){
        if(!prefs.edit().clear().commit()){notice("未能清除本机保存的密码，请重试。");return;}
        recalled="";remember.setChecked(false);forget.setVisibility(View.GONE);
    }

    private void fillSaved(){
        if(!recalled.isEmpty()&&recalled.contentEquals(password.getText()))password.setText("");
        recalled="";
        String name=ssid.getText().toString(),saved=recordedNetwork();
        forget.setVisibility(saved.isEmpty()?View.GONE:View.VISIBLE);
        if(!saved.isEmpty()&&saved.equals(name)){
            try{
                Cipher cipher=Cipher.getInstance("AES/GCM/NoPadding");
                cipher.init(Cipher.DECRYPT_MODE,key(false),new GCMParameterSpec(128,Base64.decode(prefs.getString(IV,""),Base64.NO_WRAP)));
                cipher.updateAAD(name.getBytes(StandardCharsets.UTF_8));
                byte[] decoded=cipher.doFinal(Base64.decode(prefs.getString(SECRET,""),Base64.NO_WRAP));
                recalled=new String(decoded,StandardCharsets.UTF_8);
                java.util.Arrays.fill(decoded,(byte)0);
                if(password.length()==0)password.setText(recalled);
            }catch(Exception ignored){ /* Missing or invalid key: enter the password again. */ }
        }
        remember.setChecked(!recalled.isEmpty());
    }

    void submitted(String name,String secret){
        if(!remember.isChecked()||secret.isEmpty()){
            if(name.equals(recordedNetwork()))forgetSaved();
            return;
        }
        try{
            Cipher cipher=Cipher.getInstance("AES/GCM/NoPadding");
            cipher.init(Cipher.ENCRYPT_MODE,key(true));cipher.updateAAD(name.getBytes(StandardCharsets.UTF_8));
            byte[] raw=secret.getBytes(StandardCharsets.UTF_8);
            byte[] encrypted;
            try{encrypted=cipher.doFinal(raw);}finally{java.util.Arrays.fill(raw,(byte)0);}
            boolean saved=prefs.edit().putString(NETWORK,name).putString(IV,Base64.encodeToString(cipher.getIV(),Base64.NO_WRAP))
                    .putString(SECRET,Base64.encodeToString(encrypted,Base64.NO_WRAP)).commit();
            if(!saved){notice("未能在手机上保存密码，可以继续配网。");return;}
            recalled=secret;forget.setVisibility(View.VISIBLE);
        }catch(Exception unavailable){notice("未能在手机上保存密码，可以继续配网。");}
    }

    private SecretKey key(boolean create)throws Exception{
        KeyStore store=KeyStore.getInstance("AndroidKeyStore");store.load(null);
        SecretKey key=(SecretKey)store.getKey(KEY_ALIAS,null);
        if(key!=null||!create)return key;
        KeyGenerator generator=KeyGenerator.getInstance(KeyProperties.KEY_ALGORITHM_AES,"AndroidKeyStore");
        generator.init(new KeyGenParameterSpec.Builder(KEY_ALIAS,KeyProperties.PURPOSE_ENCRYPT|KeyProperties.PURPOSE_DECRYPT)
                .setBlockModes(KeyProperties.BLOCK_MODE_GCM).setEncryptionPaddings(KeyProperties.ENCRYPTION_PADDING_NONE)
                .setKeySize(256).build());
        return generator.generateKey();
    }

    void permissionResult(){
        if(!requesting)return;
        requesting=false;useCurrentWifi();
    }

    void setEnabled(boolean enabled){remember.setEnabled(enabled);forget.setEnabled(enabled);useCurrent.setEnabled(enabled);}

    private void suggestCurrent(){
        if(Build.VERSION.SDK_INT>=27&&activity.checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION)!=PackageManager.PERMISSION_GRANTED){
            if(requesting)return;
            if(requested&&!activity.shouldShowRequestPermissionRationale(Manifest.permission.ACCESS_FINE_LOCATION)){
                notice("可在系统应用权限中允许精确位置，或手动填写 Wi-Fi 名称。");return;
            }
            notice("安卓需要位置权限才能读取当前 Wi-Fi 名称，也可以手动填写。");
            requesting=requested=true;
            activity.requestPermissions(new String[]{Manifest.permission.ACCESS_COARSE_LOCATION,Manifest.permission.ACCESS_FINE_LOCATION},READ_CURRENT_WIFI);
        }else useCurrentWifi();
    }

    private void useCurrentWifi(){
        String current=currentSsid(activity);
        if(current.isEmpty())notice("未能读取当前 Wi-Fi。请确认手机已连接路由器且定位已开启，或手动填写。");
        else{if(!current.contentEquals(ssid.getText()))ssid.setText(current);useCurrent.setVisibility(View.GONE);}
    }

    static String currentSsid(Context context){
        try{
            WifiManager manager=context.getApplicationContext().getSystemService(WifiManager.class);
            WifiInfo info=manager==null?null:manager.getConnectionInfo();
            String name=info==null?null:info.getSSID();
            if(name==null||"<unknown ssid>".equalsIgnoreCase(name))return "";
            if(name.length()>=2&&name.startsWith("\"")&&name.endsWith("\""))name=name.substring(1,name.length()-1);
            else if(name.matches("(?i)[0-9a-f]+"))return ""; // Android's encoded SSID, not a display name.
            return name.startsWith("VI-Setup-")||name.getBytes(StandardCharsets.UTF_8).length>32?"":name;
        }catch(SecurityException ignored){return "";}
    }

    private void notice(String message){Toast.makeText(activity,message,Toast.LENGTH_LONG).show();}
}
