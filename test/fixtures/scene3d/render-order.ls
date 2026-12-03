// Explicit render order overrides transparent distance, within each pass.
import s: lambda.scene
let vertex="void main(){gl_Position=projection_matrix*view_matrix*model_matrix*vec4(position,1.0);}"
let red="void main(){fragment_color=vec4(0.5,0.0,0.0,0.5);}"
let blue="void main(){fragment_color=vec4(0.0,0.0,0.5,0.5);}"
let black="void main(){fragment_color=vec4(0.0,0.0,0.0,1.0);}"
fn stage(id,red_order,blue_order) any^ => <scene id:id,camera:id++"-camera",width:120,height:120,background:"#000000",'tone-mapping':'none','linear-transparency':true,
 <camera id:id++"-camera",type:'orthographic',position:[0.0,0.0,3.0],view_height:2.0,near:0.1,far:10.0>;
 <mesh position:[0.0,0.0,-1.0],<geometry type:'plane',size:[2.0,2.0,1.0]>;s.shader_material(vertex,black,{}, {side:'double'})>;
 <mesh id:id++"-red",position:[0.0,0.0,0.5],'render-order':red_order,<geometry type:'plane',size:[2.0,2.0,1.0]>;s.shader_material(vertex,red,{}, {side:'double',transparent:true})>;
 <mesh id:id++"-blue",position:[0.0,0.0,0.0],'render-order':blue_order,<geometry type:'plane',size:[2.0,2.0,1.0]>;s.shader_material(vertex,blue,{}, {side:'double',transparent:true})>>;
<html <head <style "html,body{margin:0}body{display:flex}">> <body stage("default-order",0,0)^;stage("explicit-order",-1,2)^>>
