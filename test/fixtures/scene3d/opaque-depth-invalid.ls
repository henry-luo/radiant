// Bypass package validation to exercise native depth-write diagnostics.
import s: lambda.scene
let vertex="void main(){gl_Position=projection_matrix*view_matrix*model_matrix*vec4(position,1.0);}"
let fragment="void main(){fragment_color=vec4(1.0);}"
fn stage(id,custom) any^ => <scene id:id,camera:id++"-camera",width:160,height:120,
 <camera id:id++"-camera",type:'perspective',position:[0.0,0.0,3.0]>;
 <mesh s.plane();if (custom) s.shader_material(vertex,fragment,{}, {'depth-write':"invalid"}) else s.material('basic',{'depth-write':"invalid"})>>;
<html <head <style "html,body{margin:0}body{display:flex}">> <body stage("custom",true)^;stage("built",false)^>>
