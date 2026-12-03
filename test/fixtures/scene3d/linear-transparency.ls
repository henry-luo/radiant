import s: lambda.scene
import post: lambda.scene.postprocessing
let v="void main(){gl_Position=projection_matrix*view_matrix*model_matrix*vec4(position,1.0);}"
let f="void main(){fragment_color=vec4(0.5,0.0,0.0,0.5);}"
let effect="void main(){vec4 c=texture(color_input,gl_FragCoord.xy/resolution);fragment_color=vec4(0.0,c.g,c.b,c.a);}"
fn stage(id,linear,shader) any^ => <scene id:id,camera:id++"-camera",width:200,height:200,background:"#000000",'tone-mapping':'none','linear-transparency':linear,
 <camera id:id++"-camera",type:'orthographic',position:[0.0,0.0,3.0],view_height:2.0>;
 <mesh position:[0.0,0.0,-0.5],<geometry type:'plane',size:[3.0,3.0,1.0]>;s.material('basic',{color:"#000000",side:'double'})>;
 <mesh <geometry type:'plane'>;
  if (shader) s.shader_material(v,f,{}, {transparent:true,side:'double'}) else s.material('basic',{color:"#ff0000",opacity:0.5,transparent:true,side:'double'})>;
 post.chain([post.shader(effect,{}, {domain:'linear'})])>;
<html <head <style "html,body{margin:0}body{display:flex}">> <body
 stage("linear-custom",true,true)^;stage("late-custom",false,true)^;
 stage("linear-built",true,false)^;stage("late-built",false,false)^>>
