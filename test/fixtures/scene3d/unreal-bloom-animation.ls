// Bloom radius animation updates the retained HDR chain.
import s: lambda.scene
import post: lambda.scene.postprocessing
let v="out vec2 uv0;void main(){uv0=uv;gl_Position=vec4(position.xy*2.0,0.0,1.0);}"
let f="in vec2 uv0;void main(){vec3 c=vec3(0.03,0.05,0.07);if(length(uv0-vec2(0.32,0.5))<0.045)c=vec3(3.0,1.5,0.4);fragment_color=vec4(c,1.0);}"
fn stage(id,animated) any^ => <scene id:id,camera:id++"-camera",width:256,height:192,background:"#000000",'tone-mapping':'none',
 <camera id:id++"-camera",type:'orthographic',position:[0.0,0.0,3.0],view_height:2.0,near:0.1,far:10.0>;
 <mesh s.plane();s.shader_material(v,f,{}, {side:'double'})>;
 post.chain([post.effect('bloom',{id:id++"-glow",profile:'unreal',strength:0.32,threshold:0.82,*:(if (animated) {} else {radius:1.0})})]);
 if (animated) s.clip("motion",[s.track(id++"-glow.radius",[0.0,1.0,2.0],[0.0,1.0,1.0])^],{duration:2.0,autoplay:true})^>;
<html <head <style "html,body{margin:0}body{display:flex}">> <body stage("animated",true)^;stage("wide",false)^>>
