package com.youkong.voiceintercom;

import android.app.Activity;
import android.app.AlertDialog;
import android.content.SharedPreferences;
import android.content.Intent;
import android.os.Bundle;
import android.text.InputType;
import android.widget.*;
import org.json.*;
import okhttp3.*;
import java.net.URI;
import java.util.UUID;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public final class PlatformActivity extends Activity {
    private final ExecutorService worker=Executors.newSingleThreadExecutor();
    private final OkHttpClient http=new OkHttpClient.Builder().followRedirects(false).followSslRedirects(false).build();
    private SharedPreferences prefs;
    private LinearLayout body;
    private TextView status;
    private String origin, token;
    interface Work {void run() throws Exception;}
    interface FormAction {void run(EditText[] fields) throws Exception;}
    static String token(SharedPreferences p,String server){return server.equals(p.getString("platform_origin",""))?p.getString("platform_token",""):"";}
    @Override public void onCreate(Bundle state){super.onCreate(state);prefs=getSharedPreferences("intercom",MODE_PRIVATE);
        origin=prefs.getString("platform_origin","");token=prefs.getString("platform_token","");
        renderBase();if(token.isEmpty())showLogin();else refresh();}
    private void renderBase(){
        ScrollView scroll=new ScrollView(this);body=new LinearLayout(this);body.setOrientation(LinearLayout.VERTICAL);int margin=(int)(20*getResources().getDisplayMetrics().density);
        body.setPadding(margin,margin,margin,margin);scroll.addView(body);setContentView(scroll);
        TextView title=new TextView(this);title.setText("语音对讲 · 项目管理");title.setTextSize(25);body.addView(title);
        status=new TextView(this);status.setTextSize(15);body.addView(status);
    }
    private void label(String value){TextView view=new TextView(this);view.setText(value);view.setTextSize(16);view.setPadding(0,16,0,6);body.addView(view);}
    private void button(String value,Runnable action){Button button=new Button(this);button.setText(value);button.setAllCaps(false);button.setOnClickListener(v->action.run());body.addView(button);}
    private void submit(Work task){status.setText("正在处理…");worker.execute(()->{try{task.run();}catch(Exception e){String text=e.getMessage();runOnUiThread(()->{if(!isFinishing())status.setText(text==null?"操作失败":text);});}});}
    private void ui(Runnable r){runOnUiThread(()->{if(!isFinishing()&&!isDestroyed())r.run();});}
    private void form(String title,String[] labels,String[] preset,FormAction action){
        LinearLayout fields=new LinearLayout(this);fields.setOrientation(LinearLayout.VERTICAL);fields.setPadding(24,8,24,8);
        EditText[] views=new EditText[labels.length];for(int i=0;i<labels.length;i++){EditText e=new EditText(this);e.setHint(labels[i]);e.setSingleLine();
            if(labels[i].equals("密码"))e.setInputType(InputType.TYPE_CLASS_TEXT|InputType.TYPE_TEXT_VARIATION_PASSWORD);
            if(preset!=null&&preset[i]!=null)e.setText(preset[i]);views[i]=e;fields.addView(e);}
        AlertDialog dialog=new AlertDialog.Builder(this).setTitle(title).setView(fields).setNegativeButton("取消",null).setPositiveButton("确定",null).create();
        dialog.setOnShowListener(d->dialog.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(v->{try{action.run(views);dialog.dismiss();}catch(Exception e){views[0].setError(e.getMessage());}}));dialog.show();
    }
    private String request(String method,String path,JSONObject payload)throws Exception{
        Request.Builder req=new Request.Builder().url(origin+"/api/v1"+path);
        if(!token.isEmpty())req.header("Authorization","Bearer "+token);
        if(!method.equals("GET"))req.method(method,RequestBody.create(MediaType.parse("application/json"),payload==null?"{}":payload.toString()));
        try(Response response=http.newCall(req.build()).execute()){
            String data=response.body()==null?"":response.body().string();
            if(!response.isSuccessful()){
                String error="平台请求失败（"+response.code()+"）";
                try{String hint=new JSONObject(data).optString("message","");if(!hint.isEmpty())error=hint;}catch(JSONException ignored){}
                if(response.code()==401&&!token.isEmpty()){token="";prefs.edit().remove("platform_token").apply();ui(()->{renderBase();showLogin();status.setText("登录已过期，请重新登录");});}
                throw new IllegalStateException(error);
            }
            return data;
        }
    }
    private void showLogin(){label("登录后可在多台手机上接听同一台设备的来电。");
        button("登录语音对讲平台",()->form("平台登录",new String[]{"平台 HTTPS 地址","登录账号","密码"},new String[]{origin,null,null},f->{
            URI address=URI.create(f[0].getText().toString().trim().replaceAll("/+$",""));
            if(!"https".equals(address.getScheme())||address.getHost()==null||address.getUserInfo()!=null||address.getQuery()!=null||address.getFragment()!=null||!address.getPath().isEmpty())throw new IllegalArgumentException("请输入 HTTPS 平台地址");
            final String server=address.toString(),login=f[1].getText().toString(),password=f[2].getText().toString();
            submit(()->{origin=server;String install=prefs.getString("platform_install",UUID.randomUUID().toString());
                token=new JSONObject(request("POST","/auth/login",new JSONObject().put("login",login).put("password",password).put("install",install))).getString("token");
                prefs.edit().putString("platform_origin",origin).putString("platform_token",token).putString("platform_install",install).apply();load();});
        }));
        button("附近设备配置",()->startActivity(new Intent(this,NearbyProvisionActivity.class)));
    }
    private void refresh(){submit(this::load);}
    private void load()throws Exception{
        JSONObject me=new JSONObject(request("GET","/me",null));
        JSONArray projects=new JSONArray(request("GET","/projects",null));
        JSONArray devices=new JSONArray(request("GET","/devices",null));
        JSONArray invites=new JSONArray(request("GET","/invitations",null));
        ui(()->showHome(me,projects,devices,invites));
    }
    private void showHome(JSONObject me,JSONArray projects,JSONArray devices,JSONArray invites){
        renderBase();label(me.optString("name")+" · " +me.optString("accountNo"));
        button("复制我的账号号",()->{android.content.ClipboardManager clipboard=getSystemService(android.content.ClipboardManager.class);clipboard.setPrimaryClip(android.content.ClipData.newPlainText("语音对讲账号号",me.optString("accountNo")));});
        button("新建项目",()->form("新建项目",new String[]{"项目名称"},null,f->{String name=value(f[0]);submit(()->{request("POST","/projects",new JSONObject().put("name",name));load();});}));
        button("附近设备配置",()->startActivity(new Intent(this,NearbyProvisionActivity.class)));
        for(int i=0;i<invites.length();i++){JSONObject row=invites.optJSONObject(i);if(row==null)continue;
            button("接受邀请 · "+row.optString("name"),()->submit(()->{request("POST","/invitations/"+row.optLong("id")+"/accept",null);load();}));}
        for(int i=0;i<projects.length();i++){JSONObject row=projects.optJSONObject(i);if(row==null)continue;final long id=row.optLong("id");
            label(row.optString("name"));if("ADMIN".equals(row.optString("role"))){
                button("邀请项目成员",()->form("邀请项目成员",new String[]{"对方账号号"},null,f->{String account=value(f[0]);submit(()->{request("POST","/projects/"+id+"/invitations",new JSONObject().put("accountNo",account));ui(()->status.setText("邀请已发出"));});}));
                button("认领设备",()->form("认领设备",new String[]{"认领码","设备名称"},null,f->{String code=value(f[0]),name=value(f[1]);submit(()->{request("POST","/projects/"+id+"/device-claims",new JSONObject().put("code",code).put("name",name));load();});}));
            }
            for(int j=0;j<devices.length();j++){JSONObject d=devices.optJSONObject(j);if(d!=null&&d.optLong("project_id")==id)device(d,me);}
        }
        button("退出平台账号",()->submit(()->{request("POST","/auth/logout",null);token="";prefs.edit().remove("platform_token").apply();ui(()->{setResult(RESULT_OK);finish();});}));
    }
    private static boolean yes(JSONObject row,String key){return row.optBoolean(key,false)||row.optInt(key,0)!=0;}
    private static String value(EditText field){return field.getText().toString().trim();}
    private void device(JSONObject row,JSONObject me){
        final String id=row.optString("device_id"),name=row.optString("display_name");label(name+" · "+id);
        if(yes(row,"can_call")||yes(row,"receive_calls"))button("打开设备对讲",()->{
            prefs.edit().putString("server",origin).putString("device",id).putString("local",me.optString("accountNo")).apply();
            setResult(RESULT_OK);finish();
        });
        if(yes(row,"supervisor"))button("管理接听人",()->submit(()->{
            JSONArray members=new JSONArray(request("GET","/devices/"+id+"/members",null));ui(()->showMembers(name,id,members));
        }));
        if(yes(row,"supervisor"))button("设备服务器设置",()->submit(()->{
            JSONObject state=new JSONObject(request("GET","/devices/"+id+"/server",null));
            ui(()->serverSettings(id,name,state));
        }));
    }
    private void serverSettings(String id,String name,JSONObject state){
        final String host=state.optString("host");
        String result;
        switch(state.optString("result")){
            case "queued":result="等待设备验证；设备离线时请用附近配置";break;
            case "saved":result="已通过验证并保存";break;
            case "restored":result="验证失败，原服务器已重新连上";break;
            case "rollback":result="验证失败，已退回已保存的地址";break;
            case "storage_error":result="设备保存失败，已保留原设置";break;
            case "send_error":result="请求发送失败";break;
            default:result="暂无换服记录";
        }
        new AlertDialog.Builder(this).setTitle(name+" · 服务器设置").setMessage((host.isEmpty()?"":host+"\n")+result)
            .setNegativeButton("关闭",null).setPositiveButton("提交新域名",(d,w)->form("提交新域名",new String[]{"设备接入域名"},new String[]{host},f->{
                String next=value(f[0]).toLowerCase(java.util.Locale.ROOT);
                submit(()->{request("POST","/devices/"+id+"/server",new JSONObject().put("host",next));ui(()->status.setText("已提交，稍后重新打开服务器设置查看验证结果"));});
            })).show();
    }
    private void showMembers(String name,String id,JSONArray members){
        renderBase();label(name+" · 接听权限");button("返回项目",this::refresh);
        for(int i=0;i<members.length();i++){JSONObject member=members.optJSONObject(i);if(member==null)continue;
            button(member.optString("display_name")+(yes(member,"receive_calls")?" · 来电开启":" · 来电关闭"),()->{
                boolean[] flags={yes(member,"can_call"),yes(member,"receive_calls"),yes(member,"can_view_presence")};
                new AlertDialog.Builder(this).setTitle(member.optString("display_name"))
                    .setMultiChoiceItems(new String[]{"查看并呼叫设备","接收设备来电","查看生命体征"},flags,(d,w,b)->flags[w]=b)
                    .setNegativeButton("取消",null).setPositiveButton("保存",(d,w)->submit(()->{
                        request("PUT","/devices/"+id+"/members/"+member.optString("account_no"),new JSONObject().put("can_call",flags[0]).put("receive_calls",flags[1]).put("can_view_presence",flags[2]));
                        JSONArray updated=new JSONArray(request("GET","/devices/"+id+"/members",null));ui(()->showMembers(name,id,updated));
                    })).show();
            });
        }
    }
    @Override public void onDestroy(){worker.shutdownNow();super.onDestroy();}
}
