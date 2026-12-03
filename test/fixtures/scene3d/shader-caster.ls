import s: lambda.scene
let vertex="out vec3 world_p,world_n;void main(){vec4 world=model_matrix*vec4(position,1.0);world_p=world.xyz;world_n=normalize(mat3(model_matrix)*normal);gl_Position=projection_matrix*view_matrix*world;}"
let good_fragment="uniform sampler2DShadow scene_shadow_map;uniform mat4 scene_shadow_matrix;uniform vec4 scene_shadow_params;uniform float scene_shadow_size,scene_shadow_active;
in vec3 world_p,world_n;void main(){if(scene_shadow_active<0.5){fragment_color=vec4(0.0,1.0,0.0,1.0);return;}
 vec4 p=scene_shadow_matrix*vec4(world_p+normalize(world_n)*scene_shadow_params.z,1.0);vec3 q=p.xyz/p.w;
 float lit=all(greaterThanEqual(q,vec3(0.0)))&&all(lessThanEqual(q,vec3(1.0)))?texture(scene_shadow_map,vec3(q.xy,q.z+scene_shadow_params.y)):1.0;
 lit=mix(1.0,lit,scene_shadow_params.x);if(scene_shadow_size<1.0)lit=0.0;fragment_color=vec4(vec3(lit),1.0);}"
let fragment=if (sys.proc.self.env.SCENE3D_SHADER_SHADOW_CONTROL == "invalid") "uniform vec4 scene_shadow_matrix;void main(){fragment_color=scene_shadow_matrix;}" else good_fragment
let caster_test=sys.proc.self.env.SCENE3D_TEST_CASTER
let cull=if (caster_test == "cull") 1.0 else if (caster_test == "negative") -1.0 else 0.0
let interval=if (caster_test in ["cadence","frame"]) 0.25 else if (caster_test == "bad-interval") -1.0 else 0.0
let good_vertex="uniform float drift,scene_shadow_pass,scene_shadow_active;uniform sampler2DShadow scene_shadow_map;
void main(){vec3 p=position+vec3(drift+offset+camera_position.x*0.5-scene_shadow_pass,0.0,0.0);
 if(scene_shadow_active>0.5)p.x+=texture(scene_shadow_map,vec3(0.5,0.5,0.5))*0.001;
 gl_Position=projection_matrix*view_matrix*model_matrix*vec4(p,1.0);}"
let caster_vertex=if (caster_test == "type") "uniform vec3 scene_shadow_pass;void main(){gl_Position=projection_matrix*view_matrix*model_matrix*vec4(position+scene_shadow_pass,1.0);}"
 else if (caster_test == "no-input") "uniform float drift,scene_shadow_pass;void main(){vec3 p=position+vec3(drift+offset+camera_position.x*0.5-scene_shadow_pass,0.0,0.0);gl_Position=projection_matrix*view_matrix*model_matrix*vec4(p,1.0);}"
 else good_vertex
let caster_fragment="void main(){fragment_color=vec4(0.3515,0.0296,0.0144,1.0);}"
let caster_uniforms=if (caster_test == "collision") {drift:0.0,scene_shadow_pass:0.0} else {drift:0.0}
let light_tracks=if (caster_test == "frame") [s.track("sun.position",[0.0,1.0,2.0],[5.0,8.0,5.0,6.0,8.0,5.0,6.0,8.0,5.0],'vector')^] else []
let control=sys.proc.self.env.SCENE3D_SHADER_SHADOW_CONTROL == "1"
let disabled=sys.proc.self.env.SCENE3D_SHADER_SHADOW_CONTROL == "disabled";
<html <head <style "html,body{margin:0;padding:0}">> <body
 <scene id:"shadow-input-stage",width:600,height:400,camera:"shadow-input-camera",background:"#244080",'max-pixel-ratio':1.0,
  <camera id:"shadow-input-camera",type:'orthographic',position:[0.0,8.0,12.0],target:[0.0,0.0,0.0],view_height:9.0,near:0.1,far:40.0>;
  <light id:"sun",type:'directional',color:"#ffffff",position:[5.0,8.0,5.0],target:[0.0,0.0,0.0],intensity:1.0,'cast-shadow':not control,'shadow-update-interval':interval,'shadow-map-size':512,'shadow-extent':6.0,'shadow-bias':-0.0002,'shadow-normal-bias':0.01>;
  <mesh rotation:[0.0-math.pi/2.0,0.0,0.0], 'cast-shadow':false,'receive-shadow':not disabled,
   s.plane([8.0,8.0,1.0]);s.shader_material(vertex,fragment,{}, {id:"receiver",'shadow-input':true})>;
  <mesh position:[0.0,1.0,0.0], 'cast-shadow':true,'instance-count':1,'instance-data':{offset:[0.0]},bounds:[-4.0,-3.0,-4.0,4.0,4.0,4.0],'shadow-cull-distance':cull,
   s.box([1.5,2.0,1.5]);s.shader_material(caster_vertex,caster_fragment,caster_uniforms,{id:"caster",'shadow-caster':true,'shadow-input':caster_test != "no-input",transparent:caster_test in ["transparent","additive"],'blend-mode':if (caster_test == "additive") 'additive' else 'normal'})>;
  s.clip("caster-motion",[s.track("caster.uniforms.drift",[0.0,1.0,2.0],[0.0,1.0,1.0])^,
   s.track("shadow-input-camera.position",[0.0,1.0,2.0],[0.0,8.0,12.0,0.0,8.0,12.0,2.0,8.0,12.0],'vector')^,*light_tracks],{duration:2.0,autoplay:true})^> >>
