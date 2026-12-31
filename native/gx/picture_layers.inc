// SPDX-License-Identifier: MIT
// What the picture at the next display copy is made of, for the optional
// native picture extension. Recorded on the owner while a capture is on.
static bool pictureCapture=false;
static uint32_t picturePerspective=0;
// The depth row most perspective draws used (a running majority).
static float pictureDepth[2]{},nextDrawDepth[2]{};
static uint32_t pictureDepthVotes=0;

void machine_picture_capture(bool enabled) {
    pictureCapture=enabled;picturePerspective=pictureDepthVotes=0;
}
void machine_next_draw_depth(float scale,float offset) {
    nextDrawDepth[0]=scale;nextDrawDepth[1]=offset;
}
static bool picture_draw(const Command& command) {
    return command.type==CommandType::Draw && command.data.draw.type!=ShaderType::Clear;
}
static void machine_note_draw(const Command& command) {
    if(!pictureCapture || g_inOffscreen || command.flat || !picture_draw(command))return;
    ++picturePerspective;
    const auto& row=gx::g_gxState.proj.m2;
    const float scale=g_nextDrawFlat<0?row[2]:nextDrawDepth[0],offset=g_nextDrawFlat<0?row[3]:nextDrawDepth[1];
    if(pictureDepthVotes && pictureDepth[0]==scale && pictureDepth[1]==offset)++pictureDepthVotes;
    else if(pictureDepthVotes)--pictureDepthVotes;
    else {pictureDepth[0]=scale;pictureDepth[1]=offset;pictureDepthVotes=1;}
}
// Called just before a display copy resolves the current pass. Returns whether
// a perspective draw is part of the picture. When orthographic draws follow the
// last one in this pass, the pass is divided there and the picture as it was
// before them is resolved into `scene`. The draws and their order are the same.
bool machine_picture_layers(const TextureHandle& scene,ClipRect rect,float depth[2],bool& overlay,TextureHandle& display) {
    overlay=false;
    const bool perspective=picturePerspective!=0;
    depth[0]=pictureDepth[0];depth[1]=pictureDepth[1];
    picturePerspective=pictureDepthVotes=0;
    if(!perspective || g_inOffscreen || g_currentRenderPass==UINT32_MAX)return perspective;
    auto& commands=current_render_passes()[g_currentRenderPass].commands;
    size_t first=commands.size();
    while(first && !(picture_draw(commands[first-1]) && !commands[first-1].flat))--first;
    if(std::none_of(commands.begin()+first,commands.end(),picture_draw))return perspective;
    const CommandList after(commands.begin()+first,commands.end());
    commands.erase(commands.begin()+first,commands.end());
    const auto viewport=g_cachedViewport;const auto scissor=g_cachedScissor;
    for(const auto& command:commands) {
        if(command.type==CommandType::SetViewport)g_cachedViewport=command.data.setViewport;
        if(command.type==CommandType::SetScissor)g_cachedScissor=command.data.setScissor;
    }
    resolve_pass(scene,rect,false,false,false,{},0,GX_TF_RGBA8);
    display=current_render_passes()[g_currentRenderPass-1].rasterCopy;
    auto& next=current_render_passes()[g_currentRenderPass].commands;
    next.insert(next.end(),after.begin(),after.end());
    g_cachedViewport=viewport;g_cachedScissor=scissor;
    overlay=true;return perspective;
}
