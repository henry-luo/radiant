import s: lambda.scene
// SH10: a shader material reads the first cascaded directional light's cascades. Red is the sun's
// visibility, green the cascade read (0 near, 1 far), blue whether the depth span arrived; cyan
// means no cascaded light. A 2 cm bias is stated in metres through the span.
let vertex="out vec3 world_p;void main(){vec4 world=model_matrix*vec4(position,1.0);world_p=world.xyz;gl_Position=projection_matrix*view_matrix*world;}"
let good_fragment="uniform sampler2DShadow scene_shadow_cascade0,scene_shadow_cascade1;uniform mat4 scene_shadow_matrices[2];
uniform vec4 scene_shadow_ranges[2];uniform float scene_shadow_active,scene_shadow_count;in vec3 world_p;
void main(){if(scene_shadow_active<0.5||scene_shadow_count<2.0){fragment_color=vec4(0.0,1.0,1.0,1.0);return;}
 float depth=-(view_matrix*vec4(world_p,1.0)).z;int i=depth<scene_shadow_ranges[0].y?0:1;
 vec4 p=scene_shadow_matrices[i]*vec4(world_p,1.0);vec3 q=p.xyz/p.w;q.z-=0.02/scene_shadow_ranges[i].w;
 float lit=i==0?texture(scene_shadow_cascade0,q):texture(scene_shadow_cascade1,q);
 fragment_color=vec4(lit,float(i),scene_shadow_ranges[i].w>1.0?1.0:0.0,1.0);}"
let mode=sys.proc.self.env.SCENE3D_CASCADE_TEST
let fragment=if (mode == "invalid") "uniform vec4 scene_shadow_ranges[5];void main(){fragment_color=scene_shadow_ranges[4];}" else good_fragment
let cascades=if (mode == "single") 1 else 2;
<html <head <style "html,body{margin:0;padding:0}">> <body
 <scene id:"cascade-stage",width:400,height:300,camera:"cascade-camera",background:"#244080",'max-pixel-ratio':1.0,
  <camera id:"cascade-camera",type:'perspective',position:[0.0,5.0,10.0],target:[0.0,0.0,-10.0],fov:50.0,near:0.1,far:80.0>;
  <light id:"sun",type:'directional',color:"#ffffff",position:[8.0,10.0,1.0],target:[0.0,0.0,0.0],intensity:1.0,'cast-shadow':true,
   'shadow-map-size':1024,'shadow-cascades':cascades,'shadow-distance':40.0,'shadow-split':0.5>;
  <mesh rotation:[0.0-math.pi/2.0,0.0,0.0], position:[0.0,0.0,-15.0], 'cast-shadow':false,
   s.plane([20.0,60.0,1.0]);s.shader_material(vertex,fragment,{}, {id:"receiver",'shadow-input':'cascaded'})>;
  <mesh position:[0.0,1.0,2.0], 'cast-shadow':true, s.box([1.5,2.0,1.5]);s.material('basic',{color:"#a03020"})>;
  <mesh position:[0.0,2.0,-20.0], 'cast-shadow':true, s.box([4.0,4.0,4.0]);s.material('basic',{color:"#a03020"})>> >>
