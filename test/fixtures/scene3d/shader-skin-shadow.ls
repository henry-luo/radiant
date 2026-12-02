// A skinned shader caster and the built-in caster must share the same pose.
import s: lambda.scene
let vertex="void main(){gl_Position=projection_matrix*view_matrix*model_matrix*scene_skin_matrix()*vec4(position,1.0);}"
let fragment="void main(){fragment_color=vec4(1.0);}"
let tile=[-0.9,1.0,-0.3,-0.3,1.0,-0.3,-0.3,1.0,0.3,-0.9,1.0,0.3]
let ground=[-3.0,0.0,-3.0,3.0,0.0,-3.0,3.0,0.0,3.0,-3.0,0.0,3.0]
fn stage(id,custom,shadows) any^ {
 let rig=<skeleton id:id++"-rig",<bone id:id++"-root",<bone id:id++"-arm",position:[-0.6,1.0,0.0]>>>
 let slide=s.clip(id++"-slide",[s.track(id++"-arm.position",[0.0,1.0],[-0.6,1.0,0.0,0.6,1.0,0.0],'vector')],
  {autoplay:true,duration:2.0})
 let shape=s.geometry(tile,{indices:[0,2,1,0,3,2],
  'skin-indices':[1,0,0,0,1,0,0,0,1,0,0,0,1,0,0,0],
  'skin-weights':[1.0,0.0,0.0,0.0,1.0,0.0,0.0,0.0,1.0,0.0,0.0,0.0,1.0,0.0,0.0,0.0]})
 let material=if (custom) s.shader_material(vertex,fragment,{}, {'skin-input':true,'shadow-caster':true,'shadow-input':true,side:'double'})
              else s.material('basic',{color:"#ffffff",side:'double'})
 s.normalize(s.scene([
  s.camera({id:id++"-camera",position:[0.0,5.0,4.0],target:[0.0,0.0,0.0],fov:45.0}),
  s.light('ambient',{intensity:0.2}),
  s.light('directional',{position:[2.0,5.0,0.0],target:[0.0,0.0,0.0],intensity:1.0,'cast-shadow':shadows,
   'shadow-map-size':1024,'shadow-softness':1.0}),
  rig,slide,
  s.mesh(s.geometry(ground,{indices:[0,2,1,0,3,2]}),s.material('lambert',{color:"#ffffff"}),{'cast-shadow':false})^,
  s.mesh(shape,material,{skeleton:id++"-rig",bounds:[-2.0,0.0,-2.0,2.0,2.0,2.0]})^
 ],{id:id,camera:id++"-camera",width:320,height:240,background:"#000000",'tone-mapping':'none'}))^
}
<html <head <style "html,body{margin:0}body{display:flex}">> <body
 stage("native-shadow",false,true)^;stage("custom-shadow",true,true)^;stage("no-shadow",true,false)^>>
