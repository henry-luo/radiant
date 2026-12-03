// The custom shader must match native skinning for blended high palette rows.
import s: lambda.scene
let vertex="void main(){mat4 skin=scene_skin_matrix();gl_Position=projection_matrix*view_matrix*model_matrix*skin*vec4(position,1.0);}"
let fragment="void main(){fragment_color=vec4(1.0);}"
let positions=[-0.8,-0.6,0.0,0.8,-0.6,0.0,0.8,0.6,0.0,-0.8,0.6,0.0]
let joints=[1,64,0,0,1,64,0,0,1,64,0,0,1,64,0,0]
let weights=[0.75,0.25,0.0,0.0,0.25,0.75,0.0,0.0,0.25,0.75,0.0,0.0,0.75,0.25,0.0,0.0]
fn stage(id,custom,skinned) any^ {
 let rig=<skeleton id:id++"-rig",<bone id:id++"-root",*[for (i in 1 to 64) <bone id:id++"-b"++string(i)>]>>
 let shape=s.geometry(positions,{indices:[0,1,2,0,2,3], *:if (skinned) {'skin-indices':joints,'skin-weights':weights} else {}})
 let material=if (custom) s.shader_material(vertex,fragment,{}, {'skin-input':true,side:'double'})
              else s.material('basic',{color:"#ffffff",side:'double'})
 let tracks=[s.track(id++"-b1.position",[0.0,1.0],[0.0,0.0,0.0,0.6,0.0,0.0],'vector'),
             s.track(id++"-b64.position",[0.0,1.0],[0.0,0.0,0.0,0.0,0.7,0.0],'vector'),
             s.track(id++"-b64.quaternion",[0.0,1.0],[0.0,0.0,0.0,1.0,0.0,0.0,0.3826834324,0.9238795325],'quaternion')]
 s.normalize(s.scene([s.camera({id:id++"-camera",type:'orthographic',position:[0.0,0.0,3.0],view_height:3.0}),
  *if (skinned) [rig,s.clip(id++"-walk",tracks,{duration:2.0,autoplay:true})] else [],
  s.mesh(shape,material,if (skinned) {skeleton:id++"-rig"} else {})^],
  {id:id,camera:id++"-camera",width:320,height:240,background:"#000000",'tone-mapping':'none'}))^
}
<html <head <style "html,body{margin:0}body{display:flex}">> <body
 stage("native",false,true)^;stage("custom",true,true)^;stage("identity",true,false)^>>
