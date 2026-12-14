//-------------------------------------------------------------------------
//
// Reports what the in-game editor has selected, so it can be read from
// outside the game.
//
// Pointing at a surface in-game and describing it in words does not identify
// it: hundreds of polygons share a texture, and "the wall on the left" is not
// a name. Publishing the selection means the thing being looked at can be
// named exactly - which polygon, which texture, what the capture did with it,
// and what is currently set on it.
//
//-------------------------------------------------------------------------

#include "d3d12_raytrace.h"
#include "d3d12_renderdevice.h"
#include "d3d12_editor.h"
#include "c_cvars.h"
#include "zstring.h"
#include "texturemanager.h"
#include "filesystem.h"

EXTERN_CVAR(Bool, d3d12_rt_editor)

static void AppendJsonString(FString& out, const char* s)
{
	out += '"';
	for (const char* p = s; p && *p; p++)
	{
		if (*p == '"' || *p == '\\') out += '\\';
		out += *p;
	}
	out += '"';
}

// One selected entry, with everything needed to reason about it without
// having to ask what was meant.
static void AppendEntry(FString& out, D3D12Raytracer* rt, const char* key)
{
	const bool isSurface = key[0] == '@';
	// A surface key names a polygon; the texture it is built from is recorded
	// during capture, since the key itself does not carry it.
	FString texture = isSurface ? FString(rt->TextureOfSurface(key)) : FString(key);

	out += "    {\n      \"key\": ";
	AppendJsonString(out, key);
	out += ",\n      \"kind\": ";
	AppendJsonString(out, isSurface ? "surface" : "texture");
	out += ",\n      \"texture\": ";
	AppendJsonString(out, texture.GetChars());
	if (isSurface)
	{
		out += ",\n      \"describes\": ";
		AppendJsonString(out, D3D12Raytracer::DescribeSurfaceKey(key).GetChars());
	}

	// What the capture actually did with it this frame, rather than what it
	// might be expected to do.
	if (texture.IsNotEmpty())
	{
		RTMaterialDebug d = rt->DebugForMaterial(texture.GetChars());
		out.AppendFormat(",\n      \"captured_tris\": %d", d.triangles);
		out.AppendFormat(",\n      \"is_sprite\": %s", d.sprite ? "true" : "false");
		out.AppendFormat(",\n      \"two_sided\": %s", d.twoSided ? "true" : "false");
		out.AppendFormat(",\n      \"flipped\": %s", d.flipped ? "true" : "false");
		out.AppendFormat(",\n      \"has_emissive_mask\": %s", d.brightSlot >= 0 ? "true" : "false");
		// Whether that mask is a file in rtx/emission/ rather than a glow map,
		// a brightmap or a guess - the one source that can be edited per texture.
		extern const char* RTXEmissionTextureFile(const char*);
		out += ",\n      \"emission_texture\": ";
		if (const char* file = RTXEmissionTextureFile(texture.GetChars())) AppendJsonString(out, file);
		else out += "null";
		out.AppendFormat(",\n      \"emits\": %s",
			(d.brightSlot >= 0 && d.emissiveScale > 0) ? "true" : "false");
		out.AppendFormat(",\n      \"emissive_scale\": %.4f", d.emissiveScale);
		out.AppendFormat(",\n      \"player_owned\": %s", d.viewOwned ? "true" : "false");
		// A tile number does not say what a sprite is, and animation frames
		// often have no name at all; the actor class does.
		const char* cls = rt->ClassOfMaterial(texture.GetChars());
		if (cls && cls[0])
		{
			out += ",\n      \"actor_class\": ";
			AppendJsonString(out, cls);
		}
		if (d.nearestDist >= 0)
			out.AppendFormat(",\n      \"distance\": %.1f", d.nearestDist);
	}

	// What has been authored on it, distinct from what it happens to do.
	auto ov = rt->GetOverride(key, false);
	if (ov)
	{
		out.AppendFormat(",\n      \"override\": {\"emissive\": %.4f, \"tint\": [%.3f, %.3f, %.3f], "
			"\"full\": %s, \"metallic\": %.3f, \"roughness\": %.3f, \"pbr_set\": %s, \"emissive_set\": %s, \"standard_surface\": ",
			ov->emissiveScale, ov->tint[0], ov->tint[1], ov->tint[2],
			ov->fullEmissive ? "true" : "false", ov->metallic, ov->roughness,
			ov->hasPBR ? "true" : "false", ov->hasEmissive ? "true" : "false");
		AppendJsonString(out, RTXFormatStandardSurface(*ov).GetChars());
		out += "}";
	}
	else
	{
		out += ",\n      \"override\": null";
	}
	out += "\n    }";
}

//---------------------------------------------------------------------------
//
// The selection as JSON, for the state file. Empty when the editor is closed
// or the ray tracer is not running.
//
//---------------------------------------------------------------------------

FString RTXSelectionJson()
{
	auto dev = D3D12RenderDevice::Instance();
	auto rt = dev ? dev->GetRaytracer() : nullptr;
	if (!rt) return FString();

	FString out;
	out += "{\n";
	out.AppendFormat("    \"editor_open\": %s,\n", d3d12_rt_editor ? "true" : "false");

	out += "    \"hover\": ";
	AppendJsonString(out, rt->HoverName().GetChars());
	out += ",\n    \"hover_surface\": ";
	AppendJsonString(out, D3D12Raytracer::SurfaceKeyName(rt->PickedSurfaceId()).GetChars());

	out += ",\n    \"selected\": [\n";
	const auto& sels = rt->Selections();
	for (size_t i = 0; i < sels.size(); i++)
	{
		AppendEntry(out, rt, sels[i].GetChars());
		out += (i + 1 < sels.size()) ? ",\n" : "\n";
	}
	out += "    ]\n  }";
	return out;
}

//---------------------------------------------------------------------------
//
// What the renderer is doing this frame: how much geometry it captured, how
// much of it emits, and which materials those emitters are. Reported so a
// question like "why is nothing lighting this room" can be answered from the
// numbers instead of from a screenshot.
//
//---------------------------------------------------------------------------

FString RTXSceneJson()
{
	auto dev = D3D12RenderDevice::Instance();
	auto rt = dev ? dev->GetRaytracer() : nullptr;
	if (!rt) return FString();

	FString out;
	out += "{\n";
	out.AppendFormat("    \"camera_world\": [%.3f, %.3f, %.3f],\n", rt->CameraWorld()[0], rt->CameraWorld()[1], rt->CameraWorld()[2]);
	out.AppendFormat("    \"static_tris\": %u,\n    \"static_rebuilds\": %u,\n", rt->StaticTriangles(), rt->StaticInvalidations());
	out.AppendFormat("    \"captured_tris\": %u,\n", rt->CapturedTriangles());
	out.AppendFormat("    \"dlss_evaluations\": %u,\n    \"dlss_resets\": %u,\n    \"still_frames\": %u,\n",
		rt->DlssEvaluations(), rt->DlssResets(), rt->StillFrames());
	out.AppendFormat("    \"frame_ms\": %.2f,\n    \"gpu_ms\": {\"accel\": %.2f, \"trace\": %.2f, \"rr\": %.2f, \"post\": %.2f},\n",
		rt->FrameMs(), rt->GpuStageMs()[0], rt->GpuStageMs()[1], rt->GpuStageMs()[2], rt->GpuStageMs()[3]);
	{
		const float* c = rt->CpuStageMs();
		out.AppendFormat("    \"cpu_ms\": {\"capture\": %.2f, \"capture_draws\": %.2f, \"prepare\": %.2f, \"light_tree\": %.2f, \"accel\": %.2f, \"constants\": %.2f},\n",
			c[0], c[1], c[2], c[3], c[4], c[5]);
	}
	out.AppendFormat("    \"frame_split\": {\"cpu\": %.2f, \"present\": %.2f, \"between\": %.2f, \"gpu_wait\": %.2f, \"occluded\": %s, \"tearing\": %s},\n",
		dev->mStatCpuMs, dev->mStatPresentMs, dev->mStatBetweenMs, dev->mStatWaitMs, dev->mStatOccluded ? "true" : "false",
		dev->TearingSupported() ? "true" : "false");
	{
		const auto& c = rt->mCacheStatsLast;
		out.AppendFormat("    \"world_cache\": {\"world_checksum\": \"%016llx\", \"items_replayed\": %u, \"recs_replayed\": %u, \"draws\": %u, \"sprite_draws\": %u, \"model_draws\": %u, \"sprite_tris\": %u, \"model_tris\": %u, \"world_tris\": %u, \"other_tris\": %u, \"emissive_sprite\": %u, \"emissive_model\": %u, \"emissive_world\": %u, \"cacheable\": %u, \"resident\": %u, \"replay\": %u, \"fresh\": %u, \"freed\": %u, \"placed\": %u, \"repacks\": %u, \"entries\": %u, \"region_tris\": %u, \"holes\": %u, \"finish_ms\": %.2f, \"place_ms\": %.2f},\n",
			(unsigned long long)c.worldChecksum, c.itemsReplayed, c.recsReplayed, c.draws, c.spriteDraws, c.modelDraws, c.spriteTris, c.modelTris, c.worldTris, c.otherTris, c.emissiveSprite, c.emissiveModel, c.emissiveWorld, c.cacheable, c.resident, c.replay, c.fresh, c.freed, c.placed, c.repacks, (unsigned)rt->CacheEntries(), rt->RegionTris(), rt->RegionHoles(), c.finishMs, c.placeMs);
	}
	out.AppendFormat("    \"emissive_tris\": %u,\n", rt->EmissiveTriangles());
	out.AppendFormat("    \"light_nodes\": %u,\n", rt->LightNodes());
	out.AppendFormat("    \"rt_active\": %s,\n", dev->RTActive() ? "true" : "false");

	// The light list is only built while the editor is open, so say when it is
	// absent rather than reporting an empty scene.
	const auto& lights = rt->LightList();
	out.AppendFormat("    \"lights_listed\": %s,\n", d3d12_rt_editor ? "true" : "false");
	out += "    \"lights\": [";
	for (size_t i = 0; i < lights.size(); i++)
	{
		if (i) out += ", ";
		out += "{\"name\": ";
		AppendJsonString(out, lights[i].name.GetChars());
		out.AppendFormat(", \"tris\": %d, \"scale\": %.3f}", lights[i].triangles, lights[i].scale);
	}

	// The probe goes in the state file too, so the same account can be read
	// from outside the game without describing a screenshot.
	out.AppendFormat("],\n    \"probe_missed\": %u,\n    \"probe_degenerate\": %u,\n    \"probe_sky\": %.6f,\n    \"probe_indirect\": %.6f,\n    \"probe\": [", rt->ProbeMissed(), rt->ProbeDegenerate(), rt->ProbeSky(), rt->ProbeIndirect());
	static const auto* probeCvar = FindCVar("d3d12_rt_probe", nullptr);
	const std::vector<RTProbeResult> empty;
	const auto& probe = (d3d12_rt_editor || (probeCvar && probeCvar->GetGenericRep(CVAR_Bool).Bool))
		? rt->ProbeResults() : empty;
	for (size_t i = 0; i < probe.size(); i++)
	{
		const auto& r = probe[i];
		if (i) out += ", ";
		out += "{\"light\": ";
		AppendJsonString(out, r.light.GetChars());
		out.AppendFormat(", \"contribution\": %.5f, \"distance\": %.1f",
			r.contribution, r.distance);
		if (!r.blocker.IsEmpty())
		{
			out += ", \"blocked_by\": ";
			AppendJsonString(out, r.blocker.GetChars());
		}
		if (r.facingAway) out += ", \"faces_away\": true";
		out += "}";
	}
	out += "]\n  }";
	return out;
}

//---------------------------------------------------------------------------
//
// Lists what the capture put in the scene this frame, so two dumps can be
// compared. "Killing an enemy adds shadows" is answerable this way: whatever
// appears between the dump before and the dump after is what is casting them.
//
//---------------------------------------------------------------------------

unsigned RTXDumpCapture(FILE* f)
{
	auto dev = D3D12RenderDevice::Instance();
	auto rt = dev ? dev->GetRaytracer() : nullptr;
	if (!rt) return 0;

	std::vector<FString> names = rt->CapturedMaterialNames();
	unsigned n = 0;
	for (const auto& nm : names)
	{
		if (nm.IsEmpty()) continue;
		RTMaterialDebug d = rt->DebugForMaterial(nm.GetChars());
		if (d.triangles == 0) continue;
		// Identity as well as behaviour: a raw tile number says nothing about
		// what a thing is, and animation frames usually have no name at all,
		// so the actor class and the file it came from are reported too.
		FString label = nm, file;
		FTextureID id = TexMan.CheckForTexture(nm.GetChars(), ETextureType::Any);
		if (id.isValid())
		{
			auto tex = TexMan.GetGameTexture(id);
			if (tex)
			{
				// Duke's tiles carry no name of their own; the names live as
				// aliases, so the reverse map is what answers "what is this".
				extern const char* RTXTileName(int texid);
				const char* alias = RTXTileName(id.GetIndex());
				if (alias && alias[0]) label = alias;
				else if (tex->GetName().IsNotEmpty()) label = tex->GetName();
				const int lump = tex->GetSourceLump();
				if (lump >= 0)
				{
					const char* fn = fileSystem.GetFileFullName(lump);
					const char* rf = fileSystem.GetResourceFileName(fileSystem.GetFileContainer(lump));
					file.Format("%s:%s", rf ? rf : "?", fn ? fn : "?");
				}
			}
		}
		const char* cls = rt->ClassOfMaterial(nm.GetChars());
		fprintf(f, "%s name=%s class=%s file=%s tris=%d %s emits=%s scale=%.3f dist=%.0f authored=%s\n",
			nm.GetChars(), label.GetChars(), (cls && cls[0]) ? cls : "-",
			file.IsNotEmpty() ? file.GetChars() : "-",
			d.triangles, d.sprite ? "sprite" : "world",
			(d.brightSlot >= 0 && d.emissiveScale > 0) ? "yes" : "no",
			d.emissiveScale, d.nearestDist,
			rt->GetOverride(nm.GetChars(), false) && rt->GetOverride(nm.GetChars(), false)->hasEmissive ? "yes" : "no",
			// Whether the name the capture uses is the name the override is
			// filed under. If an override exists but the capture cannot find
			// it, the two are disagreeing about what this material is called.
			rt->GetOverride(nm.GetChars(), false) ? "yes" : "no",
			rt->WhiteSlotForEditor());
		n++;
	}
	return n;
}
