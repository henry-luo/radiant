import s: lambda.scene
// Two half-transparent sheets cross inside the same draw. Correct sorting
// puts red in front at the left and blue in front at the right, in either order.
let vertex="out vec3 paint;
 void main(){paint=color.rgb;gl_Position=projection_matrix*view_matrix*model_matrix*vec4(position,1.0);}"
let fragment="in vec3 paint;void main(){fragment_color=vec4(paint*0.5,0.5);}"
let red=[1.0,0.0,0.0]
let blue=[0.0,0.0,1.0]
fn panel(id,sorted,rev,aa,deep) any^ {
 let n=if (deep) 40 else 2
 let positions=[for (i in 0 to (n - 1),let z=if (deep) 0.8 - i*0.04 else if (i==0) 0.4 else -0.4,
    let right=if (deep) z else -z)
    *[-1.0,-1.0,z,1.0,-1.0,right,1.0,1.0,right,-1.0,1.0,z]]
 let colors=[for (i in 0 to (n - 1),j in 1 to 4) *(if (i==0) red else blue)]
 let indices=[for (i in 0 to (n - 1), let base=4*(if (rev) n - i - 1 else i)) *[base,base+1,base+2,base,base+2,base+3]];
 <scene id:id,width:160,height:160,camera:"eye",background:"#000000",'tone-mapping':'none',antialias:aa,'sort-layers':sorted,
  <camera id:"eye",type:'orthographic',position:[0.0,0.0,5.0],target:[0.0,0.0,0.0],view_height:2.0,near:0.1,far:20.0>;
  <mesh s.geometry(positions,{colors:colors,indices:indices});
    s.shader_material(vertex,fragment,{},{side:'double',transparent:true,'depth-layers':true})>>
}
<html <head <style "body{margin:0;display:flex}">><body
 panel("off",false,false,true,false)^;panel("sorted",true,false,true,false)^;
 panel("reverse",true,true,true,false)^;panel("single",true,false,false,false)^;
 panel("deep",true,false,true,true)^>>
