import s: lambda.scene
import post: lambda.scene.postprocessing
let bad=sys.proc.self.env.SCENE3D_POST_TEST == "invalid"
let no_light=sys.proc.self.env.SCENE3D_POST_TEST == "no-light"
let perspective=sys.proc.self.env.SCENE3D_POST_TEST == "perspective"
let fragment_a=if (bad) "uniform vec4 scene_depth;void main(){fragment_color=scene_depth;}" else "
uniform sampler2DMS scene_depth;uniform vec2 scene_depth_size;
uniform mat4 scene_inv_projection,scene_projection,scene_camera_world;
uniform vec3 scene_camera_position;
void main(){vec2 uv=gl_FragCoord.xy/resolution;ivec2 size=ivec2(scene_depth_size);
 float d=texelFetch(scene_depth,clamp(ivec2(uv*scene_depth_size),ivec2(0),size-1),0).r;
 if(d>.99999){fragment_color=vec4(0.0,0.0,1.0,.75);return;}
 vec4 v=scene_inv_projection*vec4(uv*2.0-1.0,d*2.0-1.0,1.0);v/=v.w;
 vec4 w=scene_camera_world*v,q=scene_projection*v;
 bool ok=abs(w.z)<.01&&abs(scene_camera_position.z-6.0)<.01&&abs(q.z/q.w-(d*2.0-1.0))<.001;
 fragment_color=ok?vec4(1.0,0.0,0.0,.25):vec4(0.0,1.0,0.0,.25);}"
let fragment_b="uniform sampler2D scene_half_a;uniform sampler2DShadow scene_shadow_map;
uniform mat4 scene_shadow_matrix;uniform float scene_shadow_active,expect_shadow;
void main(){vec2 uv=gl_FragCoord.xy/resolution;vec4 a=texture(scene_half_a,uv);
 vec4 q=scene_shadow_matrix*vec4(0.0,0.0,0.0,1.0);
 float sample_shadow=texture(scene_shadow_map,vec3(q.xy/q.w,0.0));
 bool ok=abs(scene_shadow_active-expect_shadow)<.01&&sample_shadow>.5;
 fragment_color=vec4(ok&&abs(a.a-.25)<.01?1.0:0.0,ok&&abs(a.a-.75)<.01?1.0:0.0,0.0,.6);}"
let fragment_out="uniform sampler2D scene_half_a,scene_half_b;
void main(){vec2 uv=gl_FragCoord.xy/resolution;vec4 a=texture(scene_half_a,uv),b=texture(scene_half_b,uv);
 fragment_color=vec4(a.r*b.r,1.0-max(a.r*b.r,a.b*b.g),a.b*b.g,1.0);}";
<html <head <style "html,body{margin:0;padding:0}">> <body
 <scene id:"post-depth-stage",width:320,height:240,camera:"camera",background:"#000000",'max-pixel-ratio':1.0,
  <camera id:"camera",type:if (perspective) 'perspective' else 'orthographic',position:[0.0,0.0,6.0],target:[0.0,0.0,0.0],fov:54.0,view_height:6.0,near:0.1,far:30.0>;
  <light type:'directional',position:[0.0,5.0,5.0],target:[0.0,0.0,0.0],intensity:1.0,'cast-shadow':not no_light,'shadow-map-size':512,'shadow-extent':5.0>;
  <mesh 'cast-shadow':true,s.plane([4.0,4.0,1.0]);s.material('standard',{color:"#ffffff"})>;
  post.chain([post.shader(fragment_a,{}, {'half-target':'a','depth-input':true}),
   post.shader(fragment_b,{expect_shadow:if (no_light) 0.0 else 1.0},{'half-target':'b','half-a-input':true,'shadow-input':true}),
   post.shader(fragment_out,{}, {'half-a-input':true,'half-b-input':true})])> >>
