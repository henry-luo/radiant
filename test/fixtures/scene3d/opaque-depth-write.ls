import s: lambda.scene
import post: lambda.scene.postprocessing
let v="void main(){gl_Position=projection_matrix*view_matrix*model_matrix*vec4(position,1.0);}"
let f="void main(){fragment_color=vec4(1.0,0.0,0.0,1.0);}"
let effect="uniform sampler2DMS scene_depth;uniform vec2 scene_depth_size;void main(){float d=texelFetch(scene_depth,ivec2(gl_FragCoord.xy),0).r;fragment_color=vec4(d<0.32?1.0:0.0,d>=0.32?1.0:0.0,0.0,1.0);}"
fn stage(id,write,shader) any^ => <scene id:id,camera:id++"-camera",width:200,height:200,background:"#000000",'tone-mapping':'none','linear-transparency':true,
 <camera id:id++"-camera",type:'orthographic',position:[0.0,0.0,3.0],view_height:2.0,near:0.1,far:10.0>;
 <mesh position:[0.0,0.0,-0.5],<geometry type:'plane',size:[3.0,3.0,1.0]>;s.material('basic',{color:"#000000",side:'double'})>;
 <mesh <geometry type:'plane'>;
  if (shader) s.shader_material(v,f,{}, {transparent:false,side:'double',*:(if (write == null) {} else {'depth-write':write})}) else s.material('basic',{color:"#ff0000",opacity:1.0,transparent:false,side:'double',*:(if (write == null) {} else {'depth-write':write})})>;
 post.chain([post.shader(effect,{}, {domain:'linear','depth-input':true})])>;
<html <head <style "html,body{margin:0}body{display:flex}">> <body
 stage("write-custom",true,true)^;stage("no-write-custom",false,true)^;
 stage("write-built",true,false)^;stage("no-write-built",false,false)^;stage("default-custom",null,true)^;stage("default-built",null,false)^>>
