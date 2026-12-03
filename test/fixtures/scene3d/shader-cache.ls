// Exercise shader caches above 32 entries, including variants of one shared
// material, reprojection overlap, failed compilation and context recovery.
import dom
import s: lambda.scene
import post: lambda.scene.postprocessing
let VERTEX="void main(){gl_Position=projection_matrix*view_matrix*model_matrix*instance_matrix*vec4(position,1.0);}"
fn fragment(index,broken) string => if (broken) "void main(){fragment_color=;}" else
 "void main(){fragment_color=vec4(float("++string(index)++")/160.0,0.25,0.5,1.0);}"
fn camera(id) element => <camera id:id,type:'orthographic',position:[0.0,0.0,5.0],target:[0.0,0.0,0.0],view_height:10.0,near:0.1,far:20.0>
fn unique_stage(phase) element => <scene id:"unique-cache",camera:"unique-camera",width:320,height:400,background:"#000000",'max-pixel-ratio':1.0,
 camera("unique-camera");
 for (i in 0 to 79) <mesh position:[float(i%8)-3.5,4.5-float(i div 8),0.0],
  <geometry type:'plane',size:[0.8,0.8,1.0]>;
  s.shader_material(VERTEX,fragment(i+phase*40,phase == 2 and i == 79),{},
   {id:"material-"++string(i),side:'double'})>;
 post.chain([post.shader("void main(){fragment_color=texture(color_input,gl_FragCoord.xy/resolution);}",{},
  {id:"identity-effect",domain:'display'})])>
fn shared_stage() element => <scene id:"shared-cache",camera:"shared-camera",width:320,height:400,background:"#000000",'max-pixel-ratio':1.0,
 camera("shared-camera");
 <resources s.shader_material(VERTEX,fragment(80,false),{}, {id:"shared-material",side:'double'})>;
 for (i in 0 to 79) <mesh position:[float(i%8)-3.5,4.5-float(i div 8),0.0],material:"shared-material",
  'instance-count':1,'instance-data':"{\"lane"++string(i)++"\":[0.0]}",
  <geometry type:'plane',size:[0.8,0.8,1.0]>>>
view <bench> state phase:0 {
 <div <button id:"next","next"><button id:"break","break"><button id:"restore","restore">;
  <section unique_stage(phase);shared_stage()>>
}
on click(evt) {
 let id=dom.get_attribute(evt.target,"id")
 if (id == "next") { phase=1 } else if (id == "break") { phase=2 } else if (id == "restore") { phase=1 }
}
<html <head <style "html,body{margin:0}section{display:flex}button{height:30px}">> <body apply(<bench>)>>
