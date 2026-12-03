import s: lambda.scene
let camera=s.camera({id:"camera",type:'perspective',position:[0.0,0.0,3.0],fov:40.0,near:0.01,far:10.0})
let glass=s.material('physical',{id:"glass",color:"#ffffff",'fresnel-rim':[0.63,0.54,0.36]})
let clip=s.clip("rim-cycle",[s.track("glass.fresnel-rim",[0.0,1.0,2.0],[0.63,0.54,0.36,0.0,0.0,0.0,0.0,0.0,0.0],'vector')^],{duration:2.0,autoplay:true})^;
<html <head <style "html,body{margin:0}body{display:flex}">> <body <scene id:"stage",camera:"camera",width:320,height:240,background:"#000000",'tone-mapping':'none',
 camera;<mesh scale:[1.6,1.36,1.6],s.sphere(14,20);glass>;clip>;
 <scene id:"editable-stage",camera:"editable-camera",width:320,height:240,background:"#000000",'tone-mapping':'none',
  s.camera({id:"editable-camera",type:'perspective',position:[0.0,0.0,3.0],fov:40.0,near:0.01,far:10.0});
  <mesh scale:[1.6,1.36,1.6],s.sphere(14,20);s.material('physical',{id:"editable-glass",color:"#ffffff",'fresnel-rim':[0.0,0.0,0.0]})>>>> 
