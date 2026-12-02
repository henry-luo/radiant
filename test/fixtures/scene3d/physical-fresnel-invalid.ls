// Bypass package validation to test native physical-rim diagnostics.
import s: lambda.scene
fn stage(id,material) any^ => <scene id:id,camera:id++"-camera",width:160,height:120,
 s.camera({id:id++"-camera",type:'perspective',position:[0.0,0.0,3.0]});<mesh s.plane();material>>;
<html <head <style "html,body{margin:0}body{display:flex}">> <body
 stage("negative",s.material('physical',{'fresnel-rim':[-1.0,0.0,0.0]}))^;
 stage("wrong-model",s.material('basic',{'fresnel-rim':[0.1,0.0,0.0]}))^>>
