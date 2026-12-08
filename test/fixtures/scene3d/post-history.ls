import s: lambda.scene
import post: lambda.scene.postprocessing
// one history effect continues its own output: red counts frames (an eighth each), green reports
// that the previous frame's depth and camera arrived; a context loss starts the count afresh. `half`
// runs it on half target a, shown by a main-chain copy; `twice` and `writer` are invalid chains.
let mode=sys.proc.self.env.SCENE3D_POST_TEST
let fragment="
uniform sampler2D scene_history,scene_previous_depth;uniform float scene_history_valid,pulse;
uniform sampler2DMS scene_depth;uniform mat4 scene_view,scene_previous_view,scene_previous_projection,scene_projection;
uniform mat4 scene_previous_inv_projection,scene_previous_camera_world,scene_camera_world;
void main(){vec2 uv=gl_FragCoord.xy/resolution;vec4 h=texture(scene_history,uv);
 float d=texelFetch(scene_depth,ivec2(gl_FragCoord.xy),0).r,p=texture(scene_previous_depth,uv).r;
 bool valid=scene_history_valid>.5,same=abs(d-p)<1e-7&&scene_previous_view==scene_view&&
  scene_previous_projection==scene_projection&&abs(scene_previous_camera_world[3].z-6.0)<1e-5&&
  abs((scene_previous_inv_projection*scene_previous_projection)[1][1]-1.0)<1e-5;
 fragment_color=vec4(valid?min(h.r+.125,1.0):.125,valid&&same?1.0:0.0,pulse*0.0,1.0);}"
let effect=post.shader(fragment,{pulse:0.0},{id:"history",'depth-input':true,'history-input':true})
let half=post.shader(fragment,{pulse:0.0},{id:"history",'depth-input':true,'history-input':true,'half-target':'a'})
let show=post.shader("uniform sampler2D scene_half_a;void main(){fragment_color=texture(scene_half_a,gl_FragCoord.xy/resolution);}",
 {},{'half-a-input':true})
let effects=if (mode == "twice") [effect,post.shader(fragment,{pulse:0.0},{'history-input':true})]
 else if (mode == "half") [half,show]
 else if (mode == "writer") [half,post.shader(fragment,{pulse:0.0},{'depth-input':true,'half-target':'a'}),show]
 else [effect];
<html <head <style "html,body{margin:0;padding:0}">> <body
 <scene id:"post-history-stage",width:160,height:120,camera:"camera",background:"#000000",'max-pixel-ratio':1.0,
  <camera id:"camera",type:'perspective',position:[0.0,0.0,6.0],target:[0.0,0.0,0.0],fov:54.0,near:0.1,far:30.0>;
  <mesh s.plane([8.0,8.0,1.0]);s.material('basic',{color:"#ffffff"})>;
  post.chain(effects);
  s.clip("pulse",[s.track("history.uniforms.pulse",[0.0,10.0],[0.0,1.0])],{duration:10.0,autoplay:true})> >>
