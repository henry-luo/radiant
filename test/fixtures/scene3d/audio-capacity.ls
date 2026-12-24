// D5.5.2 and D9.5.6v2. Exercise the native limits through the script adapter.
import dom
import runtime: lambda.scene.runtime
import pcm: lambda.audio.pcm

view <fixture> state marker: 0 {
    <main <button id:"load", "Load and queue"><button id:"release", "Cancel and drop">
        <scene id:"world", camera:"camera", width:128, height:128,
            <camera id:"camera", type:'perspective', position:[0.0,0.0,5.0], target:[0.0,0.0,0.0]>;
            for (i in 0 to 62) <'audio-bus' id:"bus"++string(i)>;
            for (i in 0 to 255) <'audio-source' id:"src"++string(i), clip:"wave0",
                spatial:"none", bus:"bus62", gain:0.001>>>
}
on click(evt) {
    let scene = dom.get_element_by_id(dom.root_node(evt.target), "world")
    let snap = runtime.audio_snapshot(scene)^
    if (dom.get_attribute(evt.target, "id") == "load") {
        let bytes = pcm.wav([for (i in 0 to 63) 0.25], 48000)^
        for (i in 0 to 4095) {
            runtime.audio_clip(scene, {session:snap.session, id:"wave"++string(i), expected:0, bytes:bytes})^
        }
        let overflow = runtime.audio_clip(scene, {session:snap.session, id:"excess", expected:0, bytes:bytes}) ^ { null }
        dom.set_attribute(evt.target, "rejected", if (overflow == null) "yes" else "no")
        let bank = runtime.audio_snapshot(scene)^
        dom.set_attribute(evt.target, "clips", string(len(bank.clips)^))
        dom.set_attribute(evt.target, "sources", string(len(bank.sources)^))
        dom.set_attribute(evt.target, "buses", string(len(bank.buses)^))
        let deadline = bank.audio_frame + 480000
        for (batch in 0 to 127) {
            let events = [for (j in 0 to 31) {
                let src = bank.sources[(batch%8)*32+j];
                {source:src.id, identity:src.identity, op:"play", clip_identity:bank.clips[0].identity, frame:deadline + (batch div 8)*4800}
            }]
            runtime.audio_schedule(scene, {session:bank.session, epoch:bank.cue_epoch,
                sequence:bank.cue_sequence+batch+1, events:events})^
        }
        let queued = runtime.audio_snapshot(scene)^
        dom.set_attribute(evt.target, "pending", string(len(queued.cue_pending)^))
        dom.set_attribute(evt.target, "readers", string(queued.document_players)^)
        dom.set_attribute(evt.target, "armed", string(queued.sources[255].armed)^)
    } else {
        let cleared = runtime.audio_cues_cancel(scene, {session:snap.session, epoch:snap.cue_epoch})^
        let dropped = runtime.audio_clip_drop(scene, {session:snap.session, id:"wave0", identity:cleared.clips[0].identity})^
        dom.set_attribute(evt.target, "pending", string(len(dropped.cue_pending)^))
        dom.set_attribute(evt.target, "history", string(len(dropped.cue_history)^))
        dom.set_attribute(evt.target, "readers", string(dropped.document_players)^)
        dom.set_attribute(evt.target, "evicted", string(dropped.cue_history_dropped)^)
        dom.set_attribute(evt.target, "clips", string(len(dropped.clips)^))
    }
    return 'handled'
}
<html <head <style "html,body{margin:0}button{height:32px}scene3d{display:block;width:128px;height:128px}">> <body apply(<fixture>)>>
