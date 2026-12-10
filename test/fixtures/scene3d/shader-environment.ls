import s: lambda.scene
// SH11: shader materials read the prefiltered environment. The environment's content paints each
// direction as 0.5 + 0.5 * direction (red if its own environment input were active while it is
// captured); the left sphere reads it sharp along its normal, the right one at roughness one.
// Magenta means the input is inactive.
let vertex="out vec3 world_p,world_n;void main(){vec4 world=model_matrix*vec4(position,1.0);world_p=world.xyz;world_n=mat3(model_matrix)*normal;gl_Position=projection_matrix*view_matrix*world;}"
let paint="in vec3 world_p,world_n;void main(){fragment_color=scene_environment_active>0.5?vec4(1.0,0.0,0.0,1.0):vec4(0.5+0.5*normalize(world_p),1.0);}"
let read="uniform float roughness;in vec3 world_p,world_n;void main(){if(scene_environment_active<0.5){fragment_color=vec4(1.0,0.0,1.0,1.0);return;}
 fragment_color=vec4(scene_environment_radiance(normalize(world_n),roughness),1.0);}"
let mode=sys.proc.self.env.SCENE3D_ENVIRONMENT_TEST
let lit=mode != "none"
let reader=if (mode == "owned") s.shader_material(vertex,read,{roughness:0.0,scene_environment:1.0},{'environment-input':true})
    else s.shader_material(vertex,read,{roughness:0.0},{'environment-input':true});
<html <head <style "html,body{margin:0;padding:0}">> <body
 <scene id:"environment-stage",width:400,height:200,camera:"environment-camera",background:"#202020",'max-pixel-ratio':1.0,
  environment:if (lit) "directions" else null,
  <camera id:"environment-camera",type:'orthographic',position:[0.0,0.0,6.0],target:[0.0,0.0,0.0],view_height:2.0,near:0.1,far:20.0>;
  <resources <environment id:"directions", <mesh scale:[4.0,4.0,4.0], s.sphere(16,32);
   s.shader_material(vertex,paint,{},{side:'back','environment-input':true})>>>;
  <mesh position:[-1.0,0.0,0.0], scale:[1.8,1.8,1.8], s.sphere(32,64); reader>;
  <mesh position:[1.0,0.0,0.0], scale:[1.8,1.8,1.8], s.sphere(32,64);
   s.shader_material(vertex,read,{roughness:1.0},{'environment-input':true})>> >>
