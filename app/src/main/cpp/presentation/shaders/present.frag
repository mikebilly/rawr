#version 450
layout(set=0,binding=0) uniform sampler2D srcImage;
layout(set=0,binding=1) uniform sampler2D overlayImage;
layout(push_constant) uniform PC { uint quarterTurns; float srcAspect; float dstAspect; uint diagnosticMode; uint overlayEnabled; float cornerRadius; uint exifOrientation; uint cropEnabled; float cropX0; float cropY0; float cropX1; float cropY1;
    // Lens profile undistort of the live photo viewfinder (OpenCV rational, in
    // source UV: centre, focal, output focal; k = k1,k2,p1,p2,k3,k4,k5,k6).
    uint lensWarp; float lensCx; float lensCy; float lensFx; float lensFy; float lensFxOut; float lensFyOut;
    float k1; float k2; float p1; float p2; float k3; float k4; float k5; float k6;
    // Lens profile mirror of the corrected image (bit 0 horizontal, bit 1 vertical, sensor frame).
    uint lensMirror;
    // Rawr 17U fork, DUAL front camera: 1/2 = the main picture is the low/high half of source x in [dualX0, dualX1]
    // and shows the centre of the frame there, as VideoPip records it.
    uint dualMode; float dualX0; float dualX1;
    // Audit 10 (debug.rawr.vf_max_extent): the frame's share of the texture width; 0 or 1 = all of it.
    float srcScaleX; } pc;
layout(location=0) in vec2 uv;
layout(location=0) out vec4 outColor;

vec2 sourceUv(vec2 q) {
    if(pc.exifOrientation==2u) return vec2(1.0-q.x,q.y);
    if(pc.exifOrientation==3u) return vec2(1.0-q.x,1.0-q.y);
    if(pc.exifOrientation==4u) return vec2(q.x,1.0-q.y);
    if(pc.exifOrientation==5u) return vec2(q.y,q.x);
    if(pc.exifOrientation==6u) return vec2(q.y,1.0-q.x);
    if(pc.exifOrientation==7u) return vec2(1.0-q.y,1.0-q.x);
    if(pc.exifOrientation==8u) return vec2(1.0-q.y,q.x);
    if(pc.exifOrientation==1u) return q;
    if(pc.quarterTurns==1u) return vec2(q.y,1.0-q.x);
    if(pc.quarterTurns==2u) return vec2(1.0-q.x,1.0-q.y);
    if(pc.quarterTurns==3u) return vec2(1.0-q.y,q.x);
    return q;
}

// Corrected output UV -> distorted source UV.
vec2 lensSource(vec2 s) {
    vec2 c=vec2(pc.lensCx,pc.lensCy);
    vec2 x=(s-c)/vec2(pc.lensFxOut,pc.lensFyOut);
    float r2=dot(x,x);
    float radial=(1.0+r2*(pc.k1+r2*(pc.k2+r2*pc.k3)))/(1.0+r2*(pc.k4+r2*(pc.k5+r2*pc.k6)));
    vec2 d=vec2(x.x*radial+2.0*pc.p1*x.x*x.y+pc.p2*(r2+2.0*x.x*x.x),
                x.y*radial+pc.p1*(r2+2.0*x.y*x.y)+2.0*pc.p2*x.x*x.y);
    return c+d*vec2(pc.lensFx,pc.lensFy);
}

// Rawr 17U fork: lensWarp 2 = the idle video viewfinder's gyro stabilisation (geometry::PresentStabilizerWarp), in
// the lens fields: centre (lensCx, lensCy) and focal (lensFx, lensFy) in source UV, then the 3x3 rows in lensFxOut,
// lensFyOut, k1, k2, p1, p2, k3, k4, k5. Never with the lens undistort (a recording with it is not stabilised).
vec2 stabSource(vec2 s) {
    vec2 c=vec2(pc.lensCx,pc.lensCy);
    vec2 f=vec2(pc.lensFx,pc.lensFy);
    vec3 n=vec3((s-c)/f,1.0);
    vec3 p=vec3(dot(vec3(pc.lensFxOut,pc.lensFyOut,pc.k1),n),
                dot(vec3(pc.k2,pc.p1,pc.p2),n),
                dot(vec3(pc.k3,pc.k4,pc.k5),n));
    return c+f*p.xy/max(p.z,0.25);
}

void main(){
    if(pc.diagnosticMode == 1u){
        ivec2 c = ivec2(gl_FragCoord.xy) / 32;
        float v = ((c.x + c.y) & 1) == 0 ? 0.15 : 0.85;
        outColor = vec4(v,v,v,1.0);
        return;
    }

    // Scopes: rounded mask before the aspect fit, so letterbox bars never
    // square the card corners.
    if(pc.diagnosticMode >= 100u){
        float r = clamp(pc.cornerRadius, 0.0, 0.5);
        if (r > 0.0) {
            vec2 scale = vec2(pc.dstAspect, 1.0);
            vec2 halfSize = 0.5 * scale;
            vec2 d = abs((uv - vec2(0.5)) * scale) - (halfSize - vec2(r));
            float roundedDistance = length(max(d, vec2(0.0))) + min(max(d.x, d.y), 0.0) - r;
            if (roundedDistance > 0.0) discard;
        }
    }

    // Rawr 17U fork: the scope cards are translucent (premultiplied alpha, blended over the viewfinder), so
    // their letterbox is the card's own translucent black, not opaque bars.
    vec4 bars = pc.diagnosticMode >= 100u ? vec4(0,0,0,0.45) : vec4(0,0,0,1);
    vec2 q=uv;
    if(pc.dstAspect > pc.srcAspect){
        float w=pc.srcAspect/pc.dstAspect;
        q.x=(uv.x-0.5)/w+0.5;
        if(q.x<0.0||q.x>1.0){outColor=bars;return;}
    } else {
        float h=pc.dstAspect/pc.srcAspect;
        q.y=(uv.y-0.5)/h+0.5;
        if(q.y<0.0||q.y>1.0){outColor=bars;return;}
    }
    // Idle video-mode crop: the display spans the record window, not the full
    // source. The CPU passes the window in rotated-frame fractions so this
    // stays correct under quarter turns; srcAspect is the window aspect, so
    // the fit above is exact (no bars, no stretch). Applied after the fit,
    // in the same order as displayToSource (window -> full source).
    if(pc.cropEnabled != 0u){
        q=vec2(mix(pc.cropX0,pc.cropX1,q.x),mix(pc.cropY0,pc.cropY1,q.y));
    }
    vec2 s=sourceUv(q);
    if(pc.dualMode != 0u){
        float w=pc.dualX1-pc.dualX0;
        float mid=pc.dualX0+0.5*w;
        if(pc.dualMode==1u && s.x<mid) s.x+=0.25*w;
        else if(pc.dualMode==2u && s.x>=mid) s.x-=0.25*w;
    }
    if((pc.lensMirror & 1u) != 0u) s.x=1.0-s.x;
    if((pc.lensMirror & 2u) != 0u) s.y=1.0-s.y;
    if(pc.lensWarp == 2u) s=stabSource(s);
    else if(pc.lensWarp != 0u) s=lensSource(s);

    // 100+ is an application-owned auxiliary texture (scope). The same
    // aspect-fit mapping is used so waveform grids and vectorscope circles are
    // never stretched by the Compose card rectangle.
    if(pc.diagnosticMode >= 100u){
        // The scope pixels are rendered by this Vulkan SurfaceView, underneath
        // Compose. A Compose RoundedCornerShape can draw the matching border but
        // cannot clip pixels that have already been rendered here, so apply the
        // same destination-local rounded mask natively.
        // cornerRadius is expressed as radius / destination-height. Work in
        // destination-height units so the corner remains circular for non-square cards.
        float r = clamp(pc.cornerRadius, 0.0, 0.5);
        if (r > 0.0) {
            vec2 scale = vec2(pc.dstAspect, 1.0);
            vec2 halfSize = 0.5 * scale;
            vec2 d = abs((uv - vec2(0.5)) * scale) - (halfSize - vec2(r));
            float roundedDistance = length(max(d, vec2(0.0))) + min(max(d.x, d.y), 0.0) - r;
            if (roundedDistance > 0.0) discard;
        }
        outColor = texture(srcImage, s);
        return;
    }

    if(pc.diagnosticMode == 5u){
        ivec2 cell=ivec2(floor(s*vec2(16.0,12.0)));
        float b=((cell.x+cell.y)&1)==0 ? 0.15 : 0.75;
        outColor=vec4(s.x,s.y,b,1.0);
        return;
    }

    // Audit 10: a lens narrower than the viewfinder's images (17U tele 4080 in a 4096 build) fills their left
    // srcScaleX only. Everything above works in frame UV; map to the texture here, and keep the bilinear tap off the
    // unwritten columns (the overlay image has the same width).
    if(pc.srcScaleX > 0.0 && pc.srcScaleX < 1.0){
        s.x=min(s.x*pc.srcScaleX, pc.srcScaleX-0.5/float(textureSize(srcImage,0).x));
    }
    vec4 sampled=texture(srcImage,s);
    if(pc.diagnosticMode == 4u){
        vec3 x=max(sampled.rgb,vec3(0.0));
        x=x/(vec3(1.0)+x);
        x=pow(x,vec3(1.0/2.2));
        outColor=vec4(x,1.0);
        return;
    }
    if(pc.overlayEnabled != 0u){
        vec4 o=texture(overlayImage,s);
        sampled.rgb=o.rgb+sampled.rgb*(1.0-o.a);
    }
    // opaque: the swapchain pipeline blends premultiplied alpha (for the scope cards)
    outColor=vec4(sampled.rgb,1.0);
}
