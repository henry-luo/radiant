// Exercise bloom profile edits, target resizing and context recovery.
import s: lambda.scene
import post: lambda.scene.postprocessing
let v="out vec2 uv0;void main(){uv0=uv;gl_Position=vec4(position.xy*2.0,0.0,1.0);}"
let f="in vec2 uv0;void main(){vec3 c=vec3(0.03,0.05,0.07);if(length(uv0-vec2(0.32,0.5))<0.045)c=vec3(3.0,1.5,0.4);fragment_color=vec4(c,1.0);}";
<html <body <scene id:"stage",camera:"camera",width:256,height:192,background:"#000000",'tone-mapping':'none',
 <camera id:"camera",type:'orthographic',position:[0.0,0.0,3.0],view_height:2.0,near:0.1,far:10.0>;
 <mesh s.plane();s.shader_material(v,f,{}, {side:'double'})>;
 post.chain([post.effect('bloom',{id:"glow",profile:'unreal',strength:0.32,radius:0.55,threshold:0.82})])>>>
