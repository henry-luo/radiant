// An authored shadow fragment clips a shared texture and numeric uniform.
import s: lambda.scene
let vertex="out vec2 mask_uv;void main(){mask_uv=uv;gl_Position=projection_matrix*view_matrix*model_matrix*vec4(position,1.0);}"
let visible="void main(){fragment_color=vec4(0.0);}"
let masked="uniform sampler2D mask_map;uniform float gate;in vec2 mask_uv;void main(){if(gate<0.5||texture(mask_map,mask_uv).a<0.5)discard;fragment_color=vec4(1.0);}"
fn stage(id,gate,kind) any^ => <scene id:id,camera:id++"-camera",width:320,height:240,background:"#244080",'tone-mapping':'none',
 <camera id:id++"-camera",type:'orthographic',position:[0.0,8.0,10.0],target:[0.0,0.0,0.0],view_height:6.0,near:0.1,far:40.0>;
 <light type:'directional',color:"#ffffff",position:[0.0,8.0,0.01],target:[0.0,0.0,0.0],intensity:1.0,'cast-shadow':true,'shadow-map-size':512,'shadow-extent':4.0,'shadow-bias':-0.0002>;
 <resources <texture id:id++"-mask",src:"shadow-mask.png",'color-space':'linear','min-filter':9728,'mag-filter':9728>>;
 <mesh rotation:[0.0-math.pi/2.0,0.0,0.0],'cast-shadow':false,'receive-shadow':true,s.plane([6.0,6.0,1.0]);s.material('lambert',{color:"#ffffff"})>;
 <mesh rotation:[0.0-math.pi/2.0,0.0,0.0],position:[0.0,1.0,0.0],s.plane([2.0,2.0,1.0]);
  s.shader_material(vertex,visible,{mask_map:id++"-mask",gate:gate}, {id:id++"-material",side:'double',transparent:true,
    'shadow-caster':kind != "none",*:(if (kind == "mask") {'shadow-fragment':masked} else {})})>>;
<html <head <style "html,body{margin:0}body{display:flex}">> <body
 stage("masked-shadow",1.0,"mask")^;stage("unmasked-shadow",1.0,"solid")^;stage("disabled-shadow",0.0,"mask")^;stage("no-shadow",1.0,"none")^>>
