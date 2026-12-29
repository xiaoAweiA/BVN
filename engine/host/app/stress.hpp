#pragma once
class D3DRenderer;
namespace bvn {
class SwfStage;
int stressLive(SwfStage& stage,D3DRenderer& ren,int actors,int frames);
int stressEffects(SwfStage& stage,D3DRenderer& ren,int actors,int frames);
}
