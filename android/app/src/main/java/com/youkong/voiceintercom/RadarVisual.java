package com.youkong.voiceintercom;

import android.content.Context;
import android.graphics.*;
import android.os.SystemClock;
import android.view.View;

/** Illustration of the current sensing status; rings are decorative. */
final class RadarVisual extends View {
    private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path body = new Path();
    private TelemetryState.Sensing state = TelemetryState.Sensing.WAITING;
    RadarVisual(Context context) { super(context);setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO); }
    static String label(String state) {
        switch (state) {
            case "absent": return "无人";
            case "still": return "静止";
            case "moving": return "活动";
            case "present": return "有人";
            default: return "目标待确认";
        }
    }
    void state(TelemetryState.Sensing state) {
        if(this.state!=state){this.state=state;invalidate();}
    }
    @Override protected void onDraw(Canvas canvas) {
        super.onDraw(canvas);
        float d = getResources().getDisplayMetrics().density;
        float cx = getWidth()/2f, cy = getHeight()/2f, r = Math.min(cx,cy)-3*d;
        if(r<=0)return;
        boolean moving=state==TelemetryState.Sensing.MOVING;
        boolean occupied=moving||state==TelemetryState.Sensing.STILL||state==TelemetryState.Sensing.PRESENT;
        boolean measured=state==TelemetryState.Sensing.VITALS;
        boolean active=occupied||measured;
        int color=moving?0xff75bcff:active?0xff43e2c7:0xff8299ad;
        boolean animate = android.os.Build.VERSION.SDK_INT < 26 || android.animation.ValueAnimator.areAnimatorsEnabled();
        float phase = animate ? (SystemClock.uptimeMillis()%3600)/3600f : 0.35f;
        float breath = (float)(0.5+0.5*Math.sin(phase*2*Math.PI));
        paint.setStyle(Paint.Style.FILL);
        paint.setShader(new RadialGradient(cx,cy,r,new int[]{Color.argb(active ? 35+(int)(breath*15) : 18,Color.red(color),Color.green(color),Color.blue(color)),Color.TRANSPARENT},null,Shader.TileMode.CLAMP));
        canvas.drawCircle(cx,cy,r,paint); paint.setShader(null);
        paint.setStyle(Paint.Style.STROKE); paint.setStrokeWidth(d);
        for(int i=1;i<=3;i++) {
            paint.setColor(Color.argb(25+i*10,Color.red(color),Color.green(color),Color.blue(color)));
            canvas.drawCircle(cx,cy,r*i/3,paint);
        }
        if(active) {
            paint.setColor(color); paint.setStrokeWidth(2*d);
            canvas.drawArc(cx-r,cy-r,cx+r,cy+r,moving ? phase*360 : 305,moving ? 60 : 38,false,paint);
            if(moving) {
                paint.setColor(Color.argb((int)(90*(1-phase)),117,188,255));
                paint.setStrokeWidth(1.5f*d); canvas.drawCircle(cx,cy,r*(0.45f+0.55f*phase),paint);
            }
        }
        paint.setColor(color); paint.setAlpha(active ? 255 : 110);
        paint.setStrokeWidth(2*d);paint.setStrokeCap(Paint.Cap.ROUND);paint.setStrokeJoin(Paint.Join.ROUND);
        canvas.save();canvas.translate(cx,cy);canvas.scale(r/(43*d),r/(43*d));
        body.reset();
        if(state==TelemetryState.Sensing.ABSENT){
            canvas.drawLine(-10*d,0,10*d,0,paint);
        }else if(occupied){
            float drift=moving?(float)Math.sin(phase*2*Math.PI)*2*d:0;
            canvas.translate(drift,0);
            canvas.drawCircle(0,-12*d,5*d,paint);
            body.moveTo(-12*d,10*d);body.quadTo(-10*d,-3*d,0,-3*d);body.quadTo(10*d,-3*d,12*d,10*d);
            canvas.drawPath(body,paint);canvas.drawLine(-5*d,7*d,-5*d,15*d,paint);canvas.drawLine(5*d,7*d,5*d,15*d,paint);
        }else{
            body.moveTo(-19*d,0);body.lineTo(-10*d,0);body.lineTo(-5*d,-6*d);body.lineTo(0,9*d);
            body.lineTo(6*d,-11*d);body.lineTo(11*d,0);body.lineTo(19*d,0);canvas.drawPath(body,paint);
        }
        canvas.restore();paint.setStrokeCap(Paint.Cap.BUTT);
        if(active && animate && isShown() && getWindowVisibility()==VISIBLE) postInvalidateDelayed(moving ? 40 : 80);
    }
}
