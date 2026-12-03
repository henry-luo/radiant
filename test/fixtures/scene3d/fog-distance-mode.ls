// Compare default, explicit radial and camera-depth fog, including live edits.
import s: lambda.scene
fn stage(id,mode) any^ => <scene id:id,camera:id++"-camera",width:320,height:240,background:"#000000",'tone-mapping':'none',
 <camera id:id++"-camera",type:'perspective',position:[0.0,0.0,3.0],target:[0.0,0.0,0.0],fov:75.0,near:0.1,far:30.0>;
 <fog id:id++"-fog",type:'exp2',color:"#285c82",density:0.25,*:(if (mode == null) {} else {'distance-mode':mode})>;
 <mesh s.plane([20.0,20.0,1.0]);s.material('basic',{color:"#e67a32",side:'double'})>>;
<html <head <style "html,body{margin:0}body{display:flex}">> <body stage("view",'view')^;stage("radial",'radial')^;stage("default",null)^>>
