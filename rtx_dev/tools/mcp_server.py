# MCP server over a running Raze RTX session.
#
# Same job as the editor's web backend and the same module underneath
# (rtxlink), so there is one vocabulary for driving the game rather than two
# that can drift. This one exists so the assistant can inspect and change the
# session directly instead of writing a throwaway script for every question -
# most of the wrong conclusions in this project came from shell quoting
# mangling a script, or from a measurement taken against a stale build.
#
# Run: uv run --with "mcp[cli],pillow" tools/mcp_server.py
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

from mcp.server.mcpserver import MCPServer, Image
import rtxlink

mcp = MCPServer("raze-rtx")


@mcp.tool()
def state() -> dict:
    """Where the player is and how the ray tracer is configured.

    Returns map, position, sector, whether the playsim is frozen, the count of
    tics that have actually advanced the world, and every d3d12_rt_* cvar.
    """
    return rtxlink.state()


@mcp.tool()
def level_summary() -> dict:
    """Size and extent of the loaded level's geometry."""
    lv = rtxlink.level()
    xs = [w["x1"] for w in lv["walls"]] or [0]
    ys = [w["y1"] for w in lv["walls"]] or [0]
    return {
        "map": lv["map"],
        "sectors": len(lv["sectors"]),
        "walls": len(lv["walls"]),
        "extent": {"x": [min(xs), max(xs)], "y": [min(ys), max(ys)]},
    }


@mcp.tool()
def sector_info(index: int) -> dict:
    """Heights, flat textures and wall list of one sector."""
    lv = rtxlink.level()
    for s in lv["sectors"]:
        if s["i"] == index:
            walls = [w for w in lv["walls"] if w["i"] in s["walls"]]
            return {"sector": s, "wall_textures": sorted({w["tex"] for w in walls if w["tex"]})}
    return {"error": "no sector %d" % index}


@mcp.tool()
def overrides() -> dict:
    """Every texture and per-surface override currently set in the session."""
    return rtxlink.overrides()


@mcp.tool()
def set_emissive(name: str, emissive: float, r: float = 1.0, g: float = 1.0,
                 b: float = 1.0, full: bool = False) -> str:
    """Set emission on a texture ("#00784") or one surface ("@E1L1:w1234.2").

    A per-surface value overrides the texture-wide one, so a single wall can be
    lit without lighting every wall sharing its texture.
    """
    rtxlink.set_material(name, emissive, (r, g, b), full)
    return "set %s emissive=%g" % (name, emissive)


@mcp.tool()
def set_surface(name: str, metallic: float, roughness: float) -> str:
    """Set metallic/roughness on a texture or surface. roughness 0 is a mirror."""
    rtxlink.set_surface(name, metallic, roughness)
    return "set %s metallic=%g roughness=%g" % (name, metallic, roughness)


@mcp.tool()
def clear_override(name: str) -> str:
    """Return a texture or surface to its default."""
    rtxlink.clear(name)
    return "cleared %s" % name


@mcp.tool()
def save_overrides() -> str:
    """Persist the override set to rtx/materials.txt."""
    rtxlink.save()
    return "saved"


@mcp.tool()
def set_cvar(name: str, value: str) -> str:
    """Set any console variable, e.g. d3d12_rt_bounces."""
    rtxlink.cvar(name, value)
    return "%s = %s" % (name, value)


@mcp.tool()
def place_player(sector: int, x: float, y: float, yaw: float | None = None) -> str:
    """Stand the player in a named sector at x/y.

    The sector must be given: rooms are stacked at the same coordinates in
    Build, so a position alone lands the player on the wrong floor.
    """
    rtxlink.place(sector, x, y, yaw)
    return "placed in sector %d" % sector


@mcp.tool()
def freeze(on: bool = True) -> str:
    """Hold the playsim still so one frame of an animation can be judged."""
    rtxlink.freeze(on)
    return "playsim %s" % ("frozen" if on else "running")


@mcp.tool()
def step(tics: int = 1) -> str:
    """Advance the frozen playsim by a number of tics."""
    rtxlink.step(tics)
    return "stepped %d tic(s)" % tics


@mcp.tool()
def screenshot(scale: float = 0.5) -> Image:
    """The game's current frame, captured without taking window focus."""
    import io
    img = rtxlink.frame(scale)
    if img is None:
        raise RuntimeError("the game window was not found")
    buf = io.BytesIO()
    img.save(buf, format="PNG")
    return Image(data=buf.getvalue(), format="png")


if __name__ == "__main__":
    mcp.run()
