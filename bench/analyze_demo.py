#!/usr/bin/env python3
"""
Offline PR:BF2 .bf2demo Battle Analyzer & Hot-Zone Camera Generator.

Decodes BF2's GameEventManager bitstream directly from retail .bf2demo files
(using OpenBF2's exact wire layouts) to build a spatiotemporal combat heatmap:
  - KilledByEvent (deaths with exact world XYZ + killer/victim/weapon)
  - CreateObjectEvent (spawned projectiles, smoke, rockets, vehicles, kits, craters with XYZ)
  - DestroyObjectEvent (detonations & destroyed vehicles/projectiles at tracked XYZ)
  - ArtilleryEvent / SpottedEvent / EnterVehicleEvent / CreateKitEvent / HandleDropEvent

Automatically picks the highest-intensity sustained combat window (default 105s / 1.75 min)
and generates:
  1. A medium-height slow-pan + slow-turn .bf2cam track (synced to world ticks via
     demo.syncCameraAndDemo 1) that smoothly tracks the drifting combat centroid.
  2. An optional tail-truncated .bf2demo ending right after the battle window.
  3. A JSON metadata sidecar with exact tick ranges and fast-forward frame counts.
"""

from __future__ import annotations

import argparse
import json
import math
import struct
import sys
import zlib
from collections import Counter, defaultdict
from dataclasses import dataclass
from pathlib import Path
from typing import Any


# ---------------------------------------------------------------------------
# BitStream reader matching OpenBF2 IO/BitStream.cpp
# ---------------------------------------------------------------------------

_COMP_VEC_TABLE = (32, 20, 16, 12)


class BitReader:
    __slots__ = ("data", "bitpos", "total")

    def __init__(self, data: bytes) -> None:
        self.data = data
        self.bitpos = 0
        self.total = len(data) * 8

    def read_bits(self, n: int) -> int:
        if n <= 0:
            return 0
        if self.bitpos + n > self.total:
            raise EOFError("BitStream underrun")
        val = 0
        bp = self.bitpos
        data = self.data
        for i in range(n):
            b = data[bp >> 3]
            if (b >> (bp & 7)) & 1:
                val |= 1 << i
            bp += 1
        self.bitpos = bp
        return val

    def skip_bits(self, n: int) -> None:
        if self.bitpos + n > self.total:
            raise EOFError("BitStream underrun")
        self.bitpos += n

    def read_float(self) -> float:
        u = self.read_bits(32)
        return struct.unpack("<f", struct.pack("<I", u))[0]

    def read_compressed_vec(self, ref: tuple[float, float, float] = (0.0, 0.0, 0.0), scale: float = 0.01) -> tuple[float, float, float]:
        sel = self.read_bits(2)
        if sel == 0:
            return (self.read_float(), self.read_float(), self.read_float())
        width = _COMP_VEC_TABLE[sel]
        coords = []
        for i in range(3):
            sign = self.read_bits(1)
            mag = self.read_bits(width - 1)
            q = float(-mag if sign else mag)
            coords.append(q * scale + ref[i])
        return (coords[0], coords[1], coords[2])


# ---------------------------------------------------------------------------
# GameEventManager decoder (OpenBF2 Game/Main/Game.cpp + GameEvents/*.cpp)
# ---------------------------------------------------------------------------

def _skip_player_actions(br: BitReader) -> bool:
    present = br.read_bits(1)
    if present != 1:
        return True
    # Server -> client demo packets should never contain client player actions.
    return False


def _decode_event(br: BitReader, ev_type: int) -> tuple[str, dict[str, Any]] | None:
    """Decode one BF2 GameEvent from BitReader. Returns (name, fields) or None on unknown."""
    if ev_type == 1:  # ChallengeEvent
        br.skip_bits(10 * 8)
        ln = br.read_bits(8)
        br.skip_bits(ln * 8)
        return ("Challenge", {})
    if ev_type == 2:  # ChallengeResponseEvent
        br.skip_bits(32 * 8 + 32 + 32 + 32)
        return ("ChallengeResponse", {})
    if ev_type == 3:  # ConnectionTypeEvent
        br.skip_bits(3)
        return ("ConnectionType", {})
    if ev_type == 4:  # DataBlockEvent
        is_new = br.read_bits(1)
        if not is_new:
            sz = br.read_bits(8)
            br.skip_bits(sz * 8)
        else:
            br.skip_bits(64)
        return ("DataBlock", {})
    if ev_type == 5:  # CreatePlayerEvent
        team = br.read_bits(3)
        br.skip_bits(4 + 1)
        pid = br.read_bits(8)
        nid = br.read_bits(16)
        br.skip_bits(16 + 1 + 256)
        return ("CreatePlayer", {"player_id": pid, "team": team, "net_id": nid})
    if ev_type == 6:  # CreateObjectEvent
        tid = br.read_bits(32)
        nid = br.read_bits(16)
        team = br.read_bits(2)
        exp = br.read_bits(1)
        pos: tuple[float, float, float] | None = None
        if exp:
            br.skip_bits(8)
        else:
            if br.read_bits(1):
                pos = (br.read_float(), br.read_float(), br.read_float())
            if br.read_bits(1):
                br.skip_bits(96)
        return ("CreateObject", {"tid": tid, "nid": nid, "team": team, "pos": pos})
    if ev_type == 7:  # DestroyObjectEvent
        nid = br.read_bits(16)
        return ("DestroyObject", {"nid": nid})
    if ev_type == 8:  # DestroyPlayerEvent
        pid = br.read_bits(8)
        return ("DestroyPlayer", {"player_id": pid})
    if ev_type == 9:  # EnterVehicleEvent
        pid = br.read_bits(8)
        nid = br.read_bits(16)
        br.skip_bits(1)
        return ("EnterVehicle", {"player_id": pid, "nid": nid})
    if ev_type == 10:  # ExitVehicleEvent
        pid = br.read_bits(8)
        br.skip_bits(1)
        return ("ExitVehicle", {"player_id": pid})
    if ev_type == 11:  # PostRemoteEvent
        cat = br.read_bits(4)
        eid = br.read_bits(32)
        br.skip_bits(32)
        cnt = br.read_bits(8)
        if cnt:
            br.skip_bits(cnt * 8)
        return ("PostRemote", {"cat": cat, "eid": eid, "bytes": cnt})
    if ev_type == 12:  # ChangePlayerNameEvent
        br.skip_bits(8 + 32 * 8)
        return ("ChangePlayerName", {})
    if ev_type == 13:  # HandleDropEvent
        pid = br.read_bits(8)
        kit_nid = br.read_bits(16)
        veh_nid = br.read_bits(16)
        pos = (br.read_float(), br.read_float(), br.read_float())
        return ("HandleDrop", {"player_id": pid, "kit_nid": kit_nid, "veh_nid": veh_nid, "pos": pos})
    if ev_type == 14:  # HandlePickupEvent
        pid = br.read_bits(8)
        kit_nid = br.read_bits(16)
        veh_nid = br.read_bits(16)
        return ("HandlePickup", {"player_id": pid, "kit_nid": kit_nid, "veh_nid": veh_nid})
    if ev_type == 15:  # StringBlockEvent
        is_new = br.read_bits(1)
        if not is_new:
            sz = br.read_bits(8)
            br.skip_bits(sz * 8)
        else:
            br.skip_bits(8)
        return ("StringBlock", {})
    if ev_type == 16:  # JoinSquadEvent
        br.skip_bits(24)
        return ("JoinSquad", {})
    if ev_type == 17:  # LeaveSquadEvent
        br.skip_bits(25)
        return ("LeaveSquad", {})
    if ev_type == 19:  # CommanderEvent
        br.skip_bits(4 + 8 + 1 + 15)
        return ("Commander", {})
    if ev_type == 20:  # RadioMessageEvent
        br.skip_bits(8 + 8 + 2 + 8 + 5 + 3)
        return ("RadioMessage", {})
    if ev_type == 21:  # KilledByEvent
        killer = br.read_bits(8)
        victim = br.read_bits(8)
        br.skip_bits(1 + 16)
        weapon_tid = br.read_bits(32)
        veh_tid = br.read_bits(32)
        br.skip_bits(8)
        pos = br.read_compressed_vec()
        return ("KilledBy", {
            "killer": killer,
            "victim": victim,
            "weapon_tid": weapon_tid,
            "veh_tid": veh_tid,
            "pos": pos,
        })
    if ev_type == 22:  # ChangeSquadNameEvent
        br.skip_bits(24)
        ln = br.read_bits(8)
        br.skip_bits(ln * 8)
        return ("ChangeSquadName", {})
    if ev_type == 23:  # SetPrivateSquadEvent
        br.skip_bits(25)
        return ("SetPrivateSquad", {})
    if ev_type == 24:  # IssueSquadOrderEvent
        br.skip_bits(24)
        has_target = br.read_bits(1)
        if has_target:
            br.skip_bits(16)
        # 3 points * 3 floats
        br.skip_bits(9 * 32)
        br.skip_bits(8 + 1)
        return ("IssueSquadOrder", {})
    if ev_type == 25:  # InviteEvent
        br.skip_bits(25)
        return ("Invite", {})
    if ev_type == 26:  # RankEvent
        # bitsToHold(2)=2, bitsToHold(32)=6, 32, 8
        br.skip_bits(2 + 6 + 32 + 8)
        return ("Rank", {})
    if ev_type == 27:  # SetAcceptOrderEvent
        br.skip_bits(8 + 8 + 1 + 8 + 8)
        return ("SetAcceptOrder", {})
    if ev_type == 28:  # SetSquadLeaderEvent (inherits JoinSquadEvent)
        br.skip_bits(24)
        return ("SetSquadLeader", {})
    if ev_type == 29:  # SpottedEvent
        br.skip_bits(16)
        target_nid = br.read_bits(16)
        x = br.read_float()
        z = br.read_float()
        team = br.read_bits(8)
        vtype = br.read_bits(32)
        br.skip_bits(32)
        return ("Spotted", {"target_nid": target_nid, "x": x, "z": z, "team": team, "vtype": vtype})
    if ev_type == 30:  # ArtilleryEvent
        atype = br.read_bits(2)
        team = br.read_bits(32)
        if atype == 0:  # RequestFire
            tx = br.read_float()
            tz = br.read_float()
            return ("Artillery", {"team": team, "x": tx, "z": tz})
        if atype == 1:  # DidFire
            br.skip_bits(16 + 32)
        return ("Artillery", {"team": team})
    if ev_type == 31:  # CreateKitEvent
        ktid = br.read_bits(32)
        nid = br.read_bits(16)
        pos = (br.read_float(), br.read_float(), br.read_float())
        br.skip_bits(4 + 4)
        return ("CreateKit", {"tid": ktid, "nid": nid, "pos": pos})
    if ev_type == 32:  # StickyProjectileEvent
        pnid = br.read_bits(16)
        tnid = br.read_bits(16)
        if tnid != 0:
            br.skip_bits(8 + 8)
        br.skip_bits(8)
        br.skip_bits(4 * 3 * 32)
        return ("StickyProjectile", {"nid": pnid, "target_nid": tnid})
    if ev_type == 34:  # AmbientEffectAreaEvent
        br.skip_bits(16 + 8 + 16)
        pos = (br.read_float(), br.read_float(), br.read_float())
        return ("AmbientEffectArea", {"pos": pos})
    if ev_type == 35:  # VoipOnOffEvent
        br.skip_bits(9)
        return ("VoipOnOff", {})
    if ev_type == 36:  # CommanderCamEvent
        br.skip_bits(96)
        return ("CommanderCam", {})
    if ev_type == 37:  # SupplyDropEvent
        br.skip_bits(32)
        x = br.read_float()
        z = br.read_float()
        return ("SupplyDrop", {"x": x, "z": z})
    if ev_type == 38:  # VoipPlayerMuteEvent
        br.skip_bits(1 + 8 + 8)
        return ("VoipPlayerMute", {})
    if ev_type == 39:  # VoteEvent
        br.skip_bits(9 * 8 + 32)
        return ("Vote", {})
    if ev_type == 40:  # ToggleFreeCameraEvent
        return ("ToggleFreeCamera", {})
    if ev_type == 41:  # MedalEvent
        br.skip_bits(32 + 8 + 4)
        return ("Medal", {})
    if ev_type == 42:  # UnlockEvent
        br.skip_bits(2 + 8 + 2 * 7 * 4)
        return ("Unlock", {})
    if ev_type == 43:  # MissileInitEvent
        pnid = br.read_bits(16)
        pid = br.read_bits(8)
        br.skip_bits(4 + 1)
        return ("MissileInit", {"nid": pnid, "player_id": pid})
    if ev_type == 45:  # UAVEvent
        br.skip_bits(32 + 32 + 8 + 1)
        return ("UAV", {})
    if ev_type == 46:  # ContentCheckEvent
        br.skip_bits(3 * 16 * 8)
        return ("ContentCheck", {})
    if ev_type == 47:  # TargetDirectionEvent
        br.skip_bits(16 + 8 + 6 * 32)
        return ("TargetDirection", {})
    if ev_type == 48:  # EndOfRoundEvent
        br.skip_bits(96)
        return ("EndOfRound", {})
    if ev_type == 49:  # PythonCommandEvent
        br.skip_bits(32 + 8)
        argc = br.read_bits(4)
        br.skip_bits(argc * 32)
        return ("PythonCommand", {})
    if ev_type == 50:  # RequestEvent
        br.skip_bits(8 + 8 + 3)
        return ("Request", {})
    if ev_type == 51:  # DropVehicleEvent
        br.skip_bits(32 + 32 + 8 + 1)
        return ("DropVehicle", {})
    if ev_type == 54:  # VoipSessionEvent
        br.skip_bits(16)
        return ("VoipSession", {})
    if ev_type == 55:  # KickBanEvent
        br.skip_bits(8 + 1 + 8)
        return ("KickBan", {})
    if ev_type == 56:  # BeginRoundEvent
        br.skip_bits(64)
        return ("BeginRound", {})
    if ev_type == 57:  # CreateSpawnGroupEvent
        br.skip_bits(8 + 4 + 1 + 1 + 1 + 8 + 8 + 16)
        return ("CreateSpawnGroup", {})
    if ev_type == 58:  # RemoveSpawnGroupEvent
        br.skip_bits(8 + 16)
        return ("RemoveSpawnGroup", {})
    if ev_type == 59:  # UpdateTriggerEvent
        br.skip_bits(32 + 16 + 6 * 32 + 16)
        return ("UpdateTrigger", {})
    if ev_type == 60:  # GrapplingHookContainerCreateEvent
        br.skip_bits(8 + 16 + 8 + 32 + 32)
        return ("GrappleContainerCreate", {})
    if ev_type == 61:  # GrapplingHookContainerUpdateEvent
        br.skip_bits(8 + 8 + 64)
        return ("GrappleContainerUpdate", {})
    if ev_type == 62:  # GrapplingHookContainerDetachEvent
        br.skip_bits(8 + 96)
        return ("GrappleContainerDetach", {})
    if ev_type == 63:  # GrapplingHookCreateEvent
        br.skip_bits(16 + 8 + 32 + 6 * 32)
        return ("GrappleCreate", {})
    if ev_type == 64:  # GrapplingHookUpdateEvent
        br.skip_bits(16 + 8)
        br.read_compressed_vec()
        br.read_compressed_vec()
        br.skip_bits(1)
        return ("GrappleUpdate", {})
    if ev_type == 65:  # PlayerTearGassedEvent
        br.skip_bits(8 + 96)
        return ("TearGassed", {})
    if ev_type == 66:  # SetNightVisionEvent
        br.skip_bits(9)
        return ("SetNightVision", {})
    if ev_type == 68:  # VerifyPlayerTeamEvent
        br.skip_bits(32)
        return ("VerifyPlayerTeam", {})
    if ev_type == 69:  # FixPlayerTeamEvent
        br.skip_bits(32)
        return ("FixPlayerTeam", {})
    return None


def _is_valid_pos(x: float, y: float, z: float, map_bound: float = 2500.0) -> bool:
    if not (math.isfinite(x) and math.isfinite(y) and math.isfinite(z)):
        return False
    if abs(x) < 1e-3 and abs(y) < 1e-3 and abs(z) < 1e-3:
        return False
    if abs(x) > map_bound or abs(z) > map_bound or y < -100.0 or y > 1500.0:
        return False
    return True


@dataclass
class CombatSample:
    tick: int
    kind: str  # death, spawn, destroy, missile, arty, spot, veh, kit
    x: float
    y: float
    z: float
    weight: float
    player_id: int = -1


def parse_demo_events(demo_path: Path) -> dict[str, Any]:
    raw = zlib.decompress(demo_path.read_bytes())
    off = 0
    ver = struct.unpack_from("<I", raw, off)[0]
    off += 4
    strs: list[str] = []
    for _ in range(3):
        ln = struct.unpack_from("<I", raw, off)[0]
        off += 4
        strs.append(raw[off : off + ln].decode("latin1", errors="replace"))
        off += ln
    server_name, date_str, map_name = strs

    samples: list[CombatSample] = []
    event_counts: Counter[str] = Counter()
    unknown_events: Counter[int] = Counter()
    nid_pos: dict[int, tuple[float, float, float]] = {}
    # player_id -> (tick, (x, y, z)) from true world-pos events (HandleDrop, MissileInit, EnterVehicle, HandlePickup)
    player_pos: dict[int, tuple[int, tuple[float, float, float]]] = {}
    global_deaths: list[int] = []

    min_tick: int | None = None
    max_tick: int | None = None
    total_packets = 0
    ge_packets = 0
    ge_ok_packets = 0

    while off + 8 <= len(raw):
        tick, sz = struct.unpack_from("<ii", raw, off)
        off += 8
        if tick == -2:
            continue
        if sz < 0 or off + sz > len(raw):
            break
        payload = raw[off : off + sz]
        off += sz
        total_packets += 1

        if tick >= 0:
            if min_tick is None or tick < min_tick:
                min_tick = tick
            if max_tick is None or tick > max_tick:
                max_tick = tick

        if sz == 0:
            continue

        br = BitReader(payload)
        try:
            if not _skip_player_actions(br):
                continue
            ge_present = br.read_bits(1)
            if not ge_present:
                continue
            ge_packets += 1
            count = br.read_bits(8)
            _block = br.read_bits(5)
            _unused = br.read_bits(1)
            ok = True
            for _ in range(count):
                ev_type = br.read_bits(7)
                res = _decode_event(br, ev_type)
                if res is None:
                    unknown_events[ev_type] += 1
                    ok = False
                    break
                name, fields = res
                event_counts[name] += 1

                if tick < 0:
                    continue

                if name == "CreateObject":
                    pos = fields["pos"]
                    nid = fields["nid"]
                    if pos is not None and _is_valid_pos(*pos):
                        nid_pos[nid] = pos
                        samples.append(CombatSample(tick, "spawn", pos[0], pos[1], pos[2], 2.5))
                elif name == "DestroyObject":
                    nid = fields["nid"]
                    pos = nid_pos.pop(nid, None)
                    if pos is not None:
                        samples.append(CombatSample(tick, "destroy", pos[0], pos[1], pos[2], 4.0))
                elif name == "KilledBy":
                    # NOTE: KilledByEvent's compressed vector is lastHitDirection (impulse), NOT world XYZ!
                    global_deaths.append(tick)
                    vic = fields["victim"]
                    kil = fields["killer"]
                    for pid, w in ((vic, 12.0), (kil, 6.0)):
                        rec = player_pos.get(pid)
                        if rec is not None and (tick - rec[0]) <= 30 * 90:
                            px, py, pz = rec[1]
                            samples.append(CombatSample(tick, "death", px, py, pz, w, pid))
                            break
                elif name == "MissileInit":
                    pid = fields["player_id"]
                    pos = nid_pos.get(fields["nid"])
                    if pos is not None:
                        player_pos[pid] = (tick, pos)
                        samples.append(CombatSample(tick, "missile", pos[0], pos[1], pos[2], 6.0, pid))
                elif name == "Artillery" and "x" in fields:
                    x, z = fields["x"], fields["z"]
                    if _is_valid_pos(x, 0.0, z):
                        samples.append(CombatSample(tick, "arty", x, 0.0, z, 25.0))
                elif name == "Spotted":
                    x, z = fields["x"], fields["z"]
                    if _is_valid_pos(x, 0.0, z):
                        samples.append(CombatSample(tick, "spot", x, 0.0, z, 4.0))
                elif name == "EnterVehicle":
                    pid = fields["player_id"]
                    pos = nid_pos.get(fields["nid"])
                    if pos is not None:
                        player_pos[pid] = (tick, pos)
                        samples.append(CombatSample(tick, "veh", pos[0], pos[1], pos[2], 5.0, pid))
                elif name == "CreateKit":
                    pos = fields["pos"]
                    nid = fields["nid"]
                    if _is_valid_pos(*pos):
                        nid_pos[nid] = pos
                        samples.append(CombatSample(tick, "kit", pos[0], pos[1], pos[2], 5.0))
                elif name == "HandleDrop":
                    pid = fields["player_id"]
                    pos = fields["pos"]
                    if _is_valid_pos(*pos):
                        nid_pos[fields["kit_nid"]] = pos
                        player_pos[pid] = (tick, pos)
                        samples.append(CombatSample(tick, "kit", pos[0], pos[1], pos[2], 8.0, pid))
                elif name == "HandlePickup":
                    pid = fields["player_id"]
                    pos = nid_pos.get(fields["kit_nid"])
                    if pos is not None:
                        player_pos[pid] = (tick, pos)
                        samples.append(CombatSample(tick, "kit", pos[0], pos[1], pos[2], 3.0, pid))
            if ok:
                ge_ok_packets += 1
        except EOFError:
            pass

    return {
        "version": ver,
        "server_name": server_name,
        "date": date_str,
        "map_name": map_name,
        "min_tick": min_tick or 0,
        "max_tick": max_tick or 0,
        "total_packets": total_packets,
        "ge_packets": ge_packets,
        "ge_ok_packets": ge_ok_packets,
        "event_counts": dict(event_counts.most_common()),
        "unknown_events": dict(unknown_events.most_common()),
        "samples": samples,
        "global_deaths": global_deaths,
    }


def find_hot_zones(
    parsed: dict[str, Any],
    window_sec: float = 105.0,
    step_sec: float = 10.0,
    cell_size: float = 100.0,
    min_start_sec: float = 120.0,
    top_k: int = 5,
) -> list[dict[str, Any]]:
    tps = 30.0
    min_tick = parsed["min_tick"]
    max_tick = parsed["max_tick"]
    samples: list[CombatSample] = parsed["samples"]

    # Bin samples into 5-second time buckets
    bin_sec = 5.0
    bin_ticks = int(round(bin_sec * tps))
    bins: dict[int, list[CombatSample]] = defaultdict(list)
    for s in samples:
        b = (s.tick - min_tick) // bin_ticks
        bins[b].append(s)

    total_sec = (max_tick - min_tick) / tps
    win_bins = max(1, int(round(window_sec / bin_sec)))
    step_bins = max(1, int(round(step_sec / bin_sec)))
    start_min_bin = int(math.floor(min_start_sec / bin_sec))
    max_bin = int(math.floor(total_sec / bin_sec)) - win_bins

    candidates: list[dict[str, Any]] = []
    for b0 in range(start_min_bin, max(start_min_bin + 1, max_bin + 1), step_bins):
        # Accumulate per-cell weights, kind counts, and unique active players over [b0, b0 + win_bins)
        cell_score: dict[tuple[int, int], float] = defaultdict(float)
        cell_kinds: dict[tuple[int, int], Counter[str]] = defaultdict(Counter)
        cell_players: dict[tuple[int, int], set[int]] = defaultdict(set)
        win_samples: list[CombatSample] = []
        for b in range(b0, b0 + win_bins):
            for s in bins.get(b, ()):
                cx = int(math.floor(s.x / cell_size))
                cz = int(math.floor(s.z / cell_size))
                cell_score[(cx, cz)] += s.weight
                cell_kinds[(cx, cz)][s.kind] += 1
                if s.player_id >= 0:
                    cell_players[(cx, cz)].add(s.player_id)
                win_samples.append(s)

        if not cell_score:
            continue

        # Score 3x3 cell neighborhoods (300m x 300m combat zone)
        best_score = -1.0
        best_cell = (0, 0)
        best_kinds: Counter[str] = Counter()
        best_players = 0
        for (cx, cz) in cell_score:
            sc = 0.0
            kc: Counter[str] = Counter()
            players: set[int] = set()
            for dx in (-1, 0, 1):
                for dz in (-1, 0, 1):
                    nb = (cx + dx, cz + dz)
                    if nb in cell_score:
                        mult = 1.0 if (dx == 0 and dz == 0) else 0.75
                        sc += cell_score[nb] * mult
                        kc.update(cell_kinds[nb])
                        players.update(cell_players[nb])
            # Reward multi-player combined-arms engagements (infantry kits/deaths + projectiles + vehicles)
            # and dampen single-player mortar/spam spots (few unique players, zero kits/deaths)
            n_pl = len(players)
            player_factor = math.log2(2.0 + n_pl)
            infantry_act = kc["death"] + kc["kit"]
            combat_fx = kc["spawn"] + kc["destroy"] + kc["missile"] + kc["arty"]
            diversity = 1.0
            if n_pl >= 8 and infantry_act >= 6 and combat_fx >= 20:
                diversity = 1.5
            elif n_pl >= 4 and infantry_act >= 3 and combat_fx >= 10:
                diversity = 1.2
            elif n_pl <= 2:
                diversity = 0.25
            total_sc = sc * player_factor * diversity
            if total_sc > best_score:
                best_score = total_sc
                best_cell = (cx, cz)
                best_kinds = kc
                best_players = n_pl

        # Compute exact weighted centroid & Y median inside the 3x3 neighborhood
        bx, bz = best_cell
        zone_samples = [
            s for s in win_samples
            if abs(int(math.floor(s.x / cell_size)) - bx) <= 1
            and abs(int(math.floor(s.z / cell_size)) - bz) <= 1
        ]
        if not zone_samples:
            continue
        w_sum = sum(s.weight for s in zone_samples)
        cx_w = sum(s.x * s.weight for s in zone_samples) / w_sum
        cz_w = sum(s.z * s.weight for s in zone_samples) / w_sum
        ys = sorted(s.y for s in zone_samples if abs(s.y) > 0.05)
        cy_med = ys[len(ys) // 2] if ys else 30.0

        t_start_sec = b0 * bin_sec
        t_start_tick = min_tick + int(round(t_start_sec * tps))
        t_end_tick = t_start_tick + int(round(window_sec * tps))
        candidates.append({
            "score": round(best_score, 1),
            "start_sec": round(t_start_sec, 1),
            "end_sec": round(t_start_sec + window_sec, 1),
            "start_tick": t_start_tick,
            "end_tick": t_end_tick,
            "centroid": [round(cx_w, 1), round(cy_med, 1), round(cz_w, 1)],
            "cell": [bx, bz],
            "unique_players": best_players,
            "counts": dict(best_kinds),
            "zone_samples": zone_samples,
            "win_samples": win_samples,
        })

    # Non-maximum suppression: pick top_k non-overlapping windows (at least 60% apart)
    candidates.sort(key=lambda c: c["score"], reverse=True)
    picked: list[dict[str, Any]] = []
    min_gap = window_sec * 0.65
    for c in candidates:
        if all(abs(c["start_sec"] - p["start_sec"]) >= min_gap for p in picked):
            picked.append(c)
            if len(picked) >= top_k:
                break
    return picked


# ---------------------------------------------------------------------------
# Medium-height slow-pan + slow-turn .bf2cam generator (world-tick synced)
# ---------------------------------------------------------------------------

def _euler_deg_to_quat(yaw_deg: float, pitch_deg: float, roll_deg: float = 0.0) -> tuple[float, float, float, float]:
    hy = math.radians(yaw_deg) * 0.5
    hp = math.radians(pitch_deg) * 0.5
    hr = math.radians(roll_deg) * 0.5

    def qmul(a: tuple[float, float, float, float], b: tuple[float, float, float, float]) -> tuple[float, float, float, float]:
        ax, ay, az, aw = a
        bx, by, bz, bw = b
        return (
            aw * bx + ax * bw + ay * bz - az * by,
            aw * by - ax * bz + ay * bw + az * bx,
            aw * bz + ax * by - ay * bx + az * bw,
            aw * bw - ax * bx - ay * by - az * bz,
        )

    qy = (0.0, math.sin(hy), 0.0, math.cos(hy))
    qx = (math.sin(hp), 0.0, 0.0, math.cos(hp))
    qz = (0.0, 0.0, math.sin(hr), math.cos(hr))
    return qmul(qmul(qz, qx), qy)


def _look_at_yaw_pitch(eye: tuple[float, float, float], target: tuple[float, float, float]) -> tuple[float, float]:
    """Return (yaw_deg, pitch_deg) matching OpenBF2 row-major Quat::toMat (forward = +Z at yaw=0)."""
    dx = target[0] - eye[0]
    dy = target[1] - eye[1]
    dz = target[2] - eye[2]
    horiz = math.hypot(dx, dz)
    if horiz < 1e-4:
        return (0.0, -45.0)
    # In BF2 row-major Quat::toMat with q = qz * qx * qy:
    # positive pitch looks UP, negative pitch looks DOWN (matching fallujah_west.json).
    yaw_deg = math.degrees(math.atan2(dx, dz))
    pitch_deg = math.degrees(math.atan2(dy, horiz))
    return (yaw_deg, pitch_deg)


_FRUSTUM_KIND_WEIGHT = {
    "veh": 4.5,
    "death": 3.5,
    "kit": 2.5,
    "arty": 2.5,
    "spawn": 1.5,
    "destroy": 1.5,
    "missile": 1.5,
    "spot": 1.0,
}


def _pick_best_combat_azimuth(
    sample_target_fn: Any,
    all_samples: list[CombatSample],
    radius: float,
    arc_deg: float,
    fov_half_deg: float = 42.0,
    max_dist: float = 650.0,
) -> tuple[float, float, float]:
    """
    Search all 36 start azimuths (10-deg steps) x both sweep directions (+arc, -arc)
    to maximize weighted vehicles, soldiers (deaths/kits), and combat events inside
    the camera's forward horizontal frustum across the flyover.
    Returns (best_start_az_deg, best_signed_arc_deg, best_score).
    """
    if not all_samples:
        return (35.0, arc_deg, 0.0)

    cos_half = math.cos(math.radians(fov_half_deg))
    # Pre-extract (x, z, w) tuples for fast inner loop
    pts = [
        (s.x, s.z, _FRUSTUM_KIND_WEIGHT.get(s.kind, 1.0))
        for s in all_samples
    ]
    probe_us = [i / 8.0 for i in range(9)]
    probe_tgts = [sample_target_fn(u) for u in probe_us]

    best_score = -1.0
    best_start = 35.0
    best_arc = arc_deg
    for start_deg in range(0, 360, 10):
        for signed_arc in (arc_deg, -arc_deg):
            total = 0.0
            for u, tgt in zip(probe_us, probe_tgts):
                az = math.radians(start_deg + signed_arc * u)
                r = radius * (1.0 + 0.12 * math.sin(u * math.pi))
                ex = tgt[0] + math.sin(az) * r
                ez = tgt[2] + math.cos(az) * r
                # Camera looks from eye -> tgt, so forward XZ unit vector is (-sin(az), -cos(az))
                fx = -math.sin(az)
                fz = -math.cos(az)
                for px, pz, pw in pts:
                    dx = px - ex
                    dz = pz - ez
                    dist2 = dx * dx + dz * dz
                    if dist2 < 25.0 or dist2 > max_dist * max_dist:
                        continue
                    dist = math.sqrt(dist2)
                    if (dx * fx + dz * fz) / dist >= cos_half:
                        total += pw / (1.0 + (dist / 250.0) ** 2)
            if total > best_score:
                best_score = total
                best_start = float(start_deg)
                best_arc = float(signed_arc)
    return (best_start, best_arc, round(best_score, 1))


def generate_battle_cam(
    zone: dict[str, Any],
    out_cam: Path,
    height_agl: float = 24.0,
    radius: float = 75.0,
    arc_deg: float = 80.0,
    start_azimuth_deg: float | None = None,
    pre_roll_sec: float = 5.0,
) -> dict[str, Any]:
    """
    Generate a medium-height slow-pan + slow-turn .bf2cam track synced to exact world ticks.
    Smoothly tracks the 15s-binned combat centroid as the battle shifts over 90-120s.
    """
    tps = 30
    start_tick = int(zone["start_tick"])
    end_tick = int(zone["end_tick"])
    cam_start_tick = max(0, start_tick - int(round(pre_roll_sec * tps)))
    total_ticks = end_tick - cam_start_tick
    base_cx, base_cy, base_cz = zone["centroid"]

    # Build 15s-binned smoothed centroid targets inside the window
    zone_samples: list[CombatSample] = zone["zone_samples"]
    sub_ticks = 15 * tps
    n_sub = max(1, (end_tick - start_tick + sub_ticks - 1) // sub_ticks)
    sub_targets: list[tuple[float, float, float]] = []
    for i in range(n_sub):
        t0 = start_tick + i * sub_ticks
        t1 = t0 + sub_ticks
        sub = [s for s in zone_samples if t0 <= s.tick < t1]
        if sub:
            ws = sum(s.weight for s in sub)
            tx = sum(s.x * s.weight for s in sub) / ws
            tz = sum(s.z * s.weight for s in sub) / ws
            ys = sorted(s.y for s in sub if abs(s.y) > 0.05)
            ty = ys[len(ys) // 2] if ys else base_cy
            # Clamp drift to <= 80m from window centroid for smooth cinematic motion
            dx, dz = tx - base_cx, tz - base_cz
            dist = math.hypot(dx, dz)
            if dist > 80.0:
                tx = base_cx + dx * (80.0 / dist)
                tz = base_cz + dz * (80.0 / dist)
            sub_targets.append((tx, ty, tz))
        else:
            sub_targets.append((base_cx, base_cy, base_cz))

    # 3-tap moving average over sub_targets for silky look-at drift
    smoothed: list[tuple[float, float, float]] = []
    for i in range(len(sub_targets)):
        lo = max(0, i - 1)
        hi = min(len(sub_targets), i + 2)
        chunk = sub_targets[lo:hi]
        smoothed.append((
            sum(p[0] for p in chunk) / len(chunk),
            sum(p[1] for p in chunk) / len(chunk),
            sum(p[2] for p in chunk) / len(chunk),
        ))

    def sample_target(u: float) -> tuple[float, float, float]:
        if len(smoothed) == 1:
            return smoothed[0]
        f = max(0.0, min(1.0, u)) * (len(smoothed) - 1)
        idx = int(math.floor(f))
        nxt = min(len(smoothed) - 1, idx + 1)
        frac = f - idx
        frac = frac * frac * (3.0 - 2.0 * frac)
        p0, p1 = smoothed[idx], smoothed[nxt]
        return (
            p0[0] + (p1[0] - p0[0]) * frac,
            p0[1] + (p1[1] - p0[1]) * frac,
            p0[2] + (p1[2] - p0[2]) * frac,
        )

    frustum_score = 0.0
    signed_arc_deg = float(arc_deg)
    if start_azimuth_deg is None:
        all_samples = zone.get("win_samples") or zone_samples
        start_azimuth_deg, signed_arc_deg, frustum_score = _pick_best_combat_azimuth(
            sample_target, all_samples, radius=radius, arc_deg=arc_deg
        )

    buf = bytearray()
    MODE_FREE = 0
    for dt in range(total_ticks + 1):
        tick = cam_start_tick + dt
        u = dt / float(max(1, total_ticks))
        # Gentle slow-pan arc + subtle radius & altitude breathing
        az = math.radians(start_azimuth_deg + signed_arc_deg * u)
        r = radius * (1.0 + 0.12 * math.sin(u * math.pi))
        h = height_agl + 4.0 * math.sin(u * math.pi * 2.0)

        tgt = sample_target(u)
        eye = (
            tgt[0] + math.sin(az) * r,
            tgt[1] + h,
            tgt[2] + math.cos(az) * r,
        )
        # Aim slightly above ground level (+3m) so infantry/vehicles/smoke fill center frame
        aim = (tgt[0], tgt[1] + 3.0, tgt[2])
        yaw, pitch = _look_at_yaw_pitch(eye, aim)
        q = _euler_deg_to_quat(yaw, pitch, 0.0)
        buf += struct.pack(
            "<Ii4f3f",
            tick, MODE_FREE,
            q[0], q[1], q[2], q[3],
            eye[0], eye[1], eye[2],
        )

    out_cam.parent.mkdir(parents=True, exist_ok=True)
    compressed = zlib.compress(bytes(buf), level=6)
    out_cam.write_bytes(compressed)
    return {
        "cam_path": str(out_cam),
        "cam_start_tick": cam_start_tick,
        "cam_end_tick": end_tick,
        "samples": total_ticks + 1,
        "duration_sec": round(total_ticks / float(tps), 2),
        "height_agl": height_agl,
        "radius": radius,
        "start_azimuth_deg": start_azimuth_deg,
        "arc_deg": signed_arc_deg,
        "frustum_combat_score": frustum_score,
        "smoothed_targets": [[round(p[0], 1), round(p[1], 1), round(p[2], 1)] for p in smoothed],
    }


def truncate_demo_tail(demo_path: Path, out_demo: Path, end_tick: int, pad_sec: float = 5.0) -> dict[str, Any]:
    """Copy .bf2demo up to end_tick + pad_sec (preserving all init/state packets) and append EOF."""
    raw = zlib.decompress(demo_path.read_bytes())
    off = 4
    for _ in range(3):
        ln = struct.unpack_from("<I", raw, off)[0]
        off += 4 + ln
    cutoff_tick = end_tick + int(round(pad_sec * 30.0))
    out = bytearray(raw[:off])
    kept = 0
    last_tick = 0
    while off + 8 <= len(raw):
        tick, sz = struct.unpack_from("<ii", raw, off)
        off += 8
        if tick == -2:
            out += struct.pack("<ii", tick, sz)
            continue
        if sz < 0 or off + sz > len(raw):
            break
        payload = raw[off : off + sz]
        off += sz
        if tick >= 0 and tick > cutoff_tick:
            break
        out += struct.pack("<ii", tick, sz)
        if sz > 0:
            out += payload
        kept += 1
        if tick >= 0:
            last_tick = tick
    # Append valid BF2 end-of-stream empty packet
    out += struct.pack("<ii", last_tick + 1, 0)
    out_demo.parent.mkdir(parents=True, exist_ok=True)
    comp = zlib.compress(bytes(out), level=6)
    out_demo.write_bytes(comp)
    return {
        "demo_path": str(out_demo),
        "kept_frames": kept,
        "cutoff_tick": cutoff_tick,
        "compressed_mb": round(len(comp) / 1e6, 2),
    }


def main() -> int:
    ap = argparse.ArgumentParser(description="Analyze PR:BF2 .bf2demo files for peak battle hot zones & timings")
    ap.add_argument("demos", nargs="+", help="Path(s) to .bf2demo file(s)")
    ap.add_argument("--window", type=float, default=105.0, help="Hot window duration in seconds (default 105 = 1.75 min)")
    ap.add_argument("--step", type=float, default=10.0, help="Sliding window step in seconds (default 10)")
    ap.add_argument("--min-start-sec", type=float, default=120.0, help="Skip first N seconds of match (default 120)")
    ap.add_argument("--top", type=int, default=5, help="Number of top non-overlapping hot zones to report")
    ap.add_argument("--height-agl", type=float, default=24.0, help="Camera height above combat centroid (default 24m)")
    ap.add_argument("--radius", type=float, default=75.0, help="Camera orbit radius around centroid (default 75m)")
    ap.add_argument("--arc-deg", type=float, default=80.0, help="Slow turn arc in degrees over window (default 80)")
    ap.add_argument("--pre-roll", type=float, default=5.0, help="Seconds of pre-roll before peak window (default 5)")
    ap.add_argument("--emit-dir", default=None, help="If set, emit hot-zone .bf2cam, truncated .bf2demo, and JSON metadata here")
    ap.add_argument("--cam-only", action="store_true", help="Only regenerate .bf2cam & metadata if truncated .bf2demo already exists")
    ap.add_argument("--pick", type=int, default=0, help="Which ranked hot zone (0-based) to emit (default 0 = hottest)")
    ap.add_argument("--json", action="store_true", help="Print JSON summary")
    args = ap.parse_args()

    all_reports: list[dict[str, Any]] = []
    for d in args.demos:
        demo_path = Path(d).expanduser().resolve()
        if not demo_path.is_file():
            print(f"[analyze_demo] ERROR: not found: {demo_path}", file=sys.stderr)
            return 1
        parsed = parse_demo_events(demo_path)
        zones = find_hot_zones(
            parsed,
            window_sec=args.window,
            step_sec=args.step,
            min_start_sec=args.min_start_sec,
            top_k=args.top,
        )
        ge_pct = (100.0 * parsed["ge_ok_packets"] / parsed["ge_packets"]) if parsed["ge_packets"] else 0.0
        dur_sec = (parsed["max_tick"] - parsed["min_tick"]) / 30.0

        emitted: dict[str, Any] | None = None
        if args.emit_dir and zones:
            z = zones[min(args.pick, len(zones) - 1)]
            emit_dir = Path(args.emit_dir).expanduser().resolve()
            # Preserve _gpm_<mode>_<layer> suffix for prbench auto-layer detection!
            stem = demo_path.stem
            import re
            ml = re.search(r"_(gpm_[a-z0-9]+_\d+)$", stem, re.I)
            layer_suf = f"_{ml.group(1).lower()}" if ml else ""
            base_name = f"{parsed['map_name']}_battle{layer_suf}"
            cam_info = generate_battle_cam(
                z,
                emit_dir / f"{base_name}.bf2cam",
                height_agl=args.height_agl,
                radius=args.radius,
                arc_deg=args.arc_deg,
                pre_roll_sec=args.pre_roll,
            )
            demo_out = emit_dir / f"{base_name}.bf2demo"
            if args.cam_only and demo_out.is_file():
                demo_info = {
                    "demo_path": str(demo_out),
                    "kept_frames": 0,
                    "cutoff_tick": z["end_tick"] + 150,
                    "compressed_mb": round(demo_out.stat().st_size / 1e6, 2),
                }
            else:
                demo_info = truncate_demo_tail(demo_path, demo_out, z["end_tick"])
            skip_ticks = max(0, cam_info["cam_start_tick"] - parsed["min_tick"])
            emitted = {
                "base_name": base_name,
                "cam": cam_info,
                "demo": demo_info,
                "demo_start_tick": parsed["min_tick"],
                "skip_ticks_to_cam": skip_ticks,
                "zone_rank": min(args.pick, len(zones) - 1),
                "zone_score": z["score"],
                "zone_counts": z["counts"],
                "zone_centroid": z["centroid"],
            }
            meta_path = emit_dir / f"{base_name}_hotzone.json"
            meta_path.write_text(json.dumps(emitted, indent=2), encoding="utf-8")

        report = {
            "file": demo_path.name,
            "map": parsed["map_name"],
            "duration_sec": round(dur_sec, 1),
            "min_tick": parsed["min_tick"],
            "max_tick": parsed["max_tick"],
            "ge_decode_pct": round(ge_pct, 2),
            "unknown_events": parsed["unknown_events"],
            "top_events": dict(list(parsed["event_counts"].items())[:10]),
            "zones": [
                {k: v for k, v in z.items() if k not in ("zone_samples", "win_samples")}
                for z in zones
            ],
            "emitted": emitted,
        }
        all_reports.append(report)

        if not args.json:
            print("=" * 84)
            print(f"Map: {parsed['map_name']}  ({demo_path.name})")
            print(f"  Duration: {dur_sec/60:.1f} min ({parsed['min_tick']}..{parsed['max_tick']}) | "
                  f"GameEvent decode: {parsed['ge_ok_packets']:,}/{parsed['ge_packets']:,} ({ge_pct:.2f}%)")
            if parsed["unknown_events"]:
                print(f"  Unknown event IDs: {parsed['unknown_events']}")
            print(f"  Match totals: deaths={parsed['event_counts'].get('KilledBy',0):,}, "
                  f"obj_spawns={parsed['event_counts'].get('CreateObject',0):,}, "
                  f"obj_destroys={parsed['event_counts'].get('DestroyObject',0):,}, "
                  f"missiles={parsed['event_counts'].get('MissileInit',0):,}, "
                  f"arty={parsed['event_counts'].get('Artillery',0):,}, "
                  f"spotted={parsed['event_counts'].get('Spotted',0):,}")
            print(f"  Top {len(zones)} hot zones ({args.window:.0f}s window):")
            for idx, z in enumerate(zones):
                c = z["counts"]
                m0, s0 = divmod(int(z["start_sec"]), 60)
                m1, s1 = divmod(int(z["end_sec"]), 60)
                print(
                    f"    #{idx}: {m0:02d}:{s0:02d}..{m1:02d}:{s1:02d} (ticks {z['start_tick']}..{z['end_tick']}) "
                    f"score={z['score']:7.1f}  pl={z['unique_players']:2d}  centroid={z['centroid']}  "
                    f"deaths={c.get('death',0)} kits={c.get('kit',0)} spawns={c.get('spawn',0)} "
                    f"destroys={c.get('destroy',0)} missiles={c.get('missile',0)} veh={c.get('veh',0)}"
                )
            if emitted:
                print(f"  -> Emitted {emitted['cam']['cam_path']} & {emitted['demo']['demo_path']} "
                      f"({emitted['demo']['compressed_mb']} MB, skip={emitted['skip_ticks_to_cam']} ticks)")

    if args.json:
        print(json.dumps(all_reports, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
