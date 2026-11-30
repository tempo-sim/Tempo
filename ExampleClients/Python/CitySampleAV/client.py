# Copyright Tempo Simulation, LLC. All Rights Reserved

"""The session: adopt an ego, mount its rig, stream every sensor to the viewer and/or the recorder,
and start over on a new car if the ego is lost.

Everything runs on one asyncio loop, as RerunPlayground does: Tempo's gRPC aio channel belongs to the
loop it was made on. Each stream is a task; decoding and logging run on worker threads
(tempo_rerun.streaming.pump), so the loop only shuffles messages.
"""

import asyncio
import math
import random
import time
from collections import Counter
from dataclasses import replace
from typing import List, Optional

import numpy as np
import rerun as rr

import tempo_sim.tempo_core as tc
import tempo_sim.tempo_sensors as ts
import tempo_sim.TempoCore.TempoCore_pb2 as TempoCorePb
import tempo_sim.TempoCore.Time_pb2 as Time

from tempo_rerun import _compat
from tempo_rerun import conventions as conv
from tempo_rerun.blueprint import build_blueprint
from tempo_rerun.labels import ActorLabels, LabelRemap
from tempo_rerun.loggers import image as image_logger
from tempo_rerun.loggers import lidar as lidar_logger
from tempo_rerun.loggers import world as world_logger
from tempo_rerun.streaming import STATS
from tempo_rerun.ego_frame import EgoFrameLogger, follow_entity

from . import ego as ego_mod
from . import lighting
from .config import (LidarConfig, RigConfig, load_box_classes, load_label_override, load_rig, load_vehicles,
                     load_labels)
from .labels import LabelManager
from .recorder import Recorder
from .rig import MountedRig, mount_rig

EGO_ENTITY = f"{conv.WORLD}/ego"

# The cameras the viewer shows in full -- color, label and depth down a column each, in this order.
# Every other camera shows its color image only, all of them stacked in one column after these.
DETAIL_CAMERAS = ("FisheyeCamera", "FrontCamera")

# The camera columns' width together, relative to the 3D view's: 1.5 gives them three fifths of the
# window (a fifth each, with three columns) and the 3D view two fifths.
SENSOR_SHARE = 1.5


def sensor_entity(name: str) -> str:
    """A sensor's entity path, by its name alone, so it stays put when the rig moves to a new car."""
    return f"{conv.WORLD}/sensors/{name}"


async def wait_for_sim(timeout_s: float = 600.0) -> str:
    """Wait until the sim answers and has a level loaded. Returns the level name."""
    loop = asyncio.get_running_loop()
    deadline = loop.time() + timeout_s
    announced = False
    while True:
        try:
            level = (await tc.get_current_level_name()).level
            if level:
                return level
        except Exception:
            pass
        if loop.time() > deadline:
            raise RuntimeError("The sim did not answer. Is the packaged CitySample running?")
        if not announced:
            print("  Waiting for the sim ...")
            announced = True
        await asyncio.sleep(2.0)


class Session:
    def __init__(self, args, launched: bool = False):
        self.args = args
        self.launched = launched           # the client started the sim, and will stop it
        self.viewport_disabled = False
        self.fixed_step = not args.wall_clock
        self.sim_time_at_start: Optional[float] = None
        self.streaming_wall = 0.0          # wall seconds spent streaming (handovers excluded)
        self.streaming_sim = 0.0           # sim seconds that passed while streaming
        self.streaming_since: Optional[float] = None
        self.revolutions: Counter = Counter()   # lidar name -> assembled revolutions received
        self.rng = random.Random(args.seed)
        self.catalog = load_vehicles()
        classes = load_labels()
        self.labels = LabelManager(classes, label_type=args.label_type,
                                   label_override=load_label_override(classes))
        # Instance mode: the images and lidar carry instance ids, mapped back to classes client-side.
        self.remap: Optional[LabelRemap] = (LabelRemap(fixed_ids=self.labels.fixed_ids)
                                            if args.label_type == "instance" else None)
        # The classes that get boxes, 2D and 3D, and the class of each actor, for the 3D ones.
        self.box_ids = frozenset(c.id for c in load_box_classes(classes))
        self.actor_labels = ActorLabels()
        self.recorder: Optional[Recorder] = (
            Recorder(args.record, workers=args.record_workers, png_level=args.png_level)
            if args.record else None)
        self.visualize = not args.no_viz
        # 2D boxes need Instance mode. --no-bboxes only keeps them out of the viewer: with --record
        # they are still streamed and written.
        self.show_bboxes = self.remap is not None and args.bboxes
        self.stream_bboxes = self.remap is not None and (self.show_bboxes or self.recorder is not None)
        self.stream_tasks: List[asyncio.Task] = []
        self.background: List[asyncio.Task] = []
        self._ego: Optional[ego_mod.Ego] = None
        self._mounted: Optional[MountedRig] = None
        self.ego_frame: Optional[EgoFrameLogger] = None
        # How the viewer colors lidar points: --lidar-color, else the mounted rig's, else reflectivity.
        self.lidar_color: str = args.lidar_color or "reflectivity"
        self.stop = asyncio.Event()

    @property
    def ego(self) -> ego_mod.Ego:
        assert self._ego is not None, "no ego adopted yet"
        return self._ego

    @property
    def mounted(self) -> MountedRig:
        assert self._mounted is not None, "no rig mounted yet"
        return self._mounted

    # -- viewer ----------------------------------------------------------------------------------

    def _active(self, mounted: MountedRig) -> dict:
        active = {}
        for s in mounted.infos:
            if s.is_lidar:
                active[s.key] = {"points"}
            else:
                kinds = {"color"}
                detail = s.name in DETAIL_CAMERAS
                if self.args.labels and detail:
                    kinds.add("label")
                    if self.remap is not None and self.args.instance_view:
                        kinds.add("instance")
                if self.args.depth and detail:
                    kinds.add("depth")
                if self.show_bboxes:
                    kinds.add("bbox")
                active[s.key] = kinds
        return active

    def _blueprint(self, mounted: MountedRig):
        # A column for each detail camera, its color (with 2D boxes), label and depth stacked down
        # it, then one column with every other camera's color image.
        # No frustums in the 3D view: a rig's cameras sit together on the roof, and their frustums
        # only clutter the lidar.
        cameras = [s for s in mounted.infos if s.is_camera]
        detail = sorted((s for s in cameras if s.name in DETAIL_CAMERAS),
                        key=lambda s: DETAIL_CAMERAS.index(s.name))
        others = [s.key for s in cameras if s.name not in DETAIL_CAMERAS]
        columns = [[s.key] for s in detail] + ([others] if others else [])
        # Combined, the ego's entity holds the boxes, and rerun drops box centers on a view's origin
        # entity, so the view follows an empty child of it instead.
        follow = follow_entity(EGO_ENTITY) if self._combined(mounted) else EGO_ENTITY
        persisted = {e: self.args.lidar_persist_s for e in self._persisted_entities(mounted).values()}
        return build_blueprint(mounted.infos, self._active(mounted), follow_entity=follow,
                               column_per_camera=True, frustums_in_3d=False, camera_columns=columns,
                               sensor_share=SENSOR_SHARE, persisted_clouds=persisted,
                               eye=self._lidar_eye(mounted))

    def _lidar_eye(self, mounted: MountedRig):
        """--view-from-lidar: (position, look target) in the vehicle's frame, at the chosen lidar's
        origin looking 10 m along its x axis. None to keep the default eye."""
        name = self.args.view_from_lidar
        if name is None:
            return None
        lidars = [s for s in mounted.sensors if isinstance(s.config, LidarConfig)]
        chosen = next((s for s in lidars if not name or s.name == name), None)
        if chosen is None:
            print(f"  ! --view-from-lidar: rig '{mounted.rig.name}' has no lidar "
                  f"{name!r} (it has {[s.name for s in lidars]}); keeping the default view.")
            return None
        r, p, y = (math.radians(a) for a in chosen.rpy_deg)
        forward = conv.rotation_matrix(conv.euler_rpy_to_quat(r, p, y))[:, 0]
        position = np.array(chosen.position_m)
        return tuple(position.tolist()), tuple((position + 10.0 * forward).tolist())

    def _persisted_entities(self, mounted: MountedRig) -> dict:
        """Lidar key -> the world-frame entity its clouds persist on (--lidar-persist-s), or {} when
        the viewer shows only each lidar's latest scan."""
        if self.args.lidar_persist_s <= 0:
            return {}
        return {s.key: conv.persisted_cloud_entity(s.entity_path) for s in mounted.infos if s.is_lidar}

    @property
    def _point_radius(self) -> Optional[float]:
        """--lidar-point-size as rerun's radius: negative is in UI points."""
        size = self.args.lidar_point_size
        return None if size is None else -0.5 * size

    def _combined(self, mounted: MountedRig) -> bool:
        """Whether the lidar, ego and boxes are logged as one update (tempo_rerun.ego_frame)."""
        return any(s.is_lidar for s in mounted.infos) and not self.args.no_lidar_sync

    def start_viewer(self) -> None:
        _compat.init(self.args.app_id)
        _compat.start_output(live=self.visualize, connect_address=self.args.connect,
                             rrd_path=self.args.save_rrd, memory_limit=self.args.viewer_memory_limit)
        rr.log(conv.WORLD, conv.WORLD_VIEW_COORDINATES, static=True)
        rr.log("/", rr.AnnotationContext(self.labels.annotation_infos()), static=True)
        # The entity the 3D view follows when the lidar is logged in the ego's frame: an empty
        # child of the ego, given an identity transform so it exists from the start. (The
        # translation is explicit: rerun drops a Transform3D with no fields set as empty.)
        rr.log(follow_entity(EGO_ENTITY), rr.Transform3D(translation=[0.0, 0.0, 0.0]), static=True)

    @property
    def logging(self) -> bool:
        return self.visualize or bool(self.args.save_rrd)

    # -- ego + rig -------------------------------------------------------------------------------

    async def adopt_and_mount(self, exclude=()) -> None:
        ego = await ego_mod.acquire(self.catalog, self.args.vehicle, self.rng, exclude=exclude)
        await ego_mod.adopt(ego)
        await self.labels.label_ego()
        rig: RigConfig = load_rig(self.args.rig or ego.entry.rig)
        self.lidar_color = self.args.lidar_color or rig.lidar_color or "reflectivity"
        # In Fixed Step a sensor captures on the steps that fall on multiples of its period, so a
        # sensor at the step rate captures on every step, all of them together. Use that unless a
        # rate was asked for.
        rate = self.args.rate_hz or (self.args.step_hz if self.fixed_step else 0)
        if rate > 0:
            rig = replace(rig, mounts=[replace(m, sensor=replace(m.sensor, rate_hz=float(rate)))
                                       for m in rig.mounts])
        noise = self.args.lidar_range_noise_m
        if noise is not None:
            if noise < 0:
                raise ValueError("--lidar-range-noise-m can't be negative")
            rig = replace(rig, mounts=[
                replace(m, sensor=replace(m.sensor, range_noise_stddev_m=noise,
                                          range_noise_stddev_fraction=0.0 if noise == 0 else
                                          m.sensor.range_noise_stddev_fraction))
                if isinstance(m.sensor, LidarConfig) else m for m in rig.mounts])
        if self.fixed_step:
            for m in rig.mounts:
                ratio = self.args.step_hz / m.sensor.rate_hz
                if abs(ratio - round(ratio)) > 1e-6:
                    print(f"  ! {m.name} at {m.sensor.rate_hz:g} Hz doesn't divide the {self.args.step_hz} Hz "
                          f"step; it captures on the nearest steps, so its intervals will vary.")
        mounted = await mount_rig(ego.vehicle, rig, with_bboxes=self.stream_bboxes)
        for s in mounted.infos:
            s.entity = sensor_entity(s.name)
        self._ego, self._mounted = ego, mounted
        print(f"  Ego: {ego.entry.id} ({ego.entry.category}) = {ego.name}, rig '{rig.name}':")
        for s in mounted.infos:
            print(f"    - {s.describe()}")
        if self.logging:
            _compat.send_blueprint(self._blueprint(mounted))
        if self.recorder:
            self.recorder.meta.update({
                "label_type": self.args.label_type,
                "box_class_ids": sorted(self.box_ids),
                "stuff_class_ids": sorted(c.id for c in self.labels.classes if not c.instanced)})
            self.recorder.write_static(mounted_rig=mounted, vehicle_entry=ego.entry,
                                       label_infos=self.labels.annotation_infos(), cli=dict(vars(self.args)))

    # -- streams ---------------------------------------------------------------------------------

    def _spawn(self, coro, name: str, into: List[asyncio.Task]) -> None:
        async def runner():
            try:
                await coro
            except asyncio.CancelledError:
                raise
            except Exception as exc:
                print(f"  [{name}] stopped: {exc}")
        into.append(asyncio.create_task(runner(), name=name))

    def start_streams(self) -> None:
        rec, viz = self.recorder, self.logging
        if self.streaming_since is None:
            self.streaming_since = time.monotonic()
        # The cloud, the ego and the ground-truth boxes go to the viewer as one update per step, so
        # a live viewer can't show one before the others (tempo_rerun.ego_frame). One per car: the
        # last car's unfinished steps die with it.
        lidars = [s for s in self.mounted.infos if s.is_lidar]
        persisted = self._persisted_entities(self.mounted)
        # The actors' 3D boxes: streamed to show them, or to record them.
        stream_actors = self.args.ground_truth_radius_m > 0 and (self.args.boxes_3d or rec is not None)
        show_actors = viz and self.args.boxes_3d and self.args.ground_truth_radius_m > 0
        frame = None
        if viz and self._combined(self.mounted):
            frame = EgoFrameLogger(EGO_ENTITY, [s.key for s in lidars], lidar_mode=self.lidar_color,
                                   remap=self.remap, ground_truth=show_actors,
                                   persisted_entities=persisted, show_boxes=self.args.boxes_3d,
                                   point_radius=self._point_radius,
                                   point_shading=self.args.lidar_point_shading)
        self.ego_frame = frame
        for s in self.mounted.infos:
            if s.is_lidar:
                def count(_scan, name=s.name):
                    self.revolutions[name] += 1
                self._spawn(lidar_logger.stream_lidar(
                    s, self.lidar_color, remap=self.remap, visualize=viz,
                    sink=frame.lidar_sink(s.key) if frame else None, persist=s.key in persisted,
                    point_radius=self._point_radius, point_shading=self.args.lidar_point_shading,
                    taps=[count] + ([rec.lidar_tap(s.name, self.remap)] if rec else [])),
                    f"{s.name}:points", self.stream_tasks)
                continue
            self._spawn(image_logger.stream_color(
                s, visualize=viz, taps=[rec.color_tap(s.name)] if rec else []), f"{s.name}:color",
                self.stream_tasks)
            # Only the detail cameras show label and depth; the others stream them just to record.
            detail = s.name in DETAIL_CAMERAS
            if self.args.labels and (detail or rec):
                self._spawn(image_logger.stream_label(
                    s, remap=self.remap, visualize=viz and detail, log_instance=self.args.instance_view,
                    taps=[rec.label_tap(s.name, self.remap)] if rec else []),
                    f"{s.name}:label", self.stream_tasks)
            record_depth = rec is not None and not self.args.no_record_depth
            if (self.args.depth and detail) or record_depth:
                self._spawn(image_logger.stream_depth(
                    s, visualize=viz and self.args.depth and detail, view_max_m=self.args.depth_view_max_m,
                    taps=[rec.depth_tap(s.name)] if rec and record_depth else []),
                    f"{s.name}:depth", self.stream_tasks)
            if self.stream_bboxes:
                self._spawn(image_logger.stream_bbox(
                    s, classes=self.box_ids, visualize=viz and self.show_bboxes,
                    taps=[rec.bbox_tap(s.name, self.box_ids)] if rec else []), f"{s.name}:bbox",
                    self.stream_tasks)

        self._spawn(world_logger.stream_ego(
            self.ego.name, entity=EGO_ENTITY, visualize=viz, show_labels=False,
            show_box=self.args.boxes_3d, sink=frame.ego_sink if frame else None,
            taps=[rec.ego_tap()] if rec else []),
            "ego", self.stream_tasks)
        if stream_actors:
            self._spawn(world_logger.stream_ground_truth(
                self.ego.name, search_radius_m=self.args.ground_truth_radius_m, exclude=[self.ego.name],
                classify=self._box_class, visualize=show_actors, show_labels=False,
                sink=frame.actors_sink if frame and show_actors else None,
                taps=[rec.actors_tap(self.actor_labels.semantic)] if rec else []),
                "ground_truth", self.stream_tasks)

    def _box_class(self, actor_name: str) -> Optional[int]:
        """The class an actor's 3D box is drawn with, or None to not draw it."""
        sid = self.actor_labels.semantic(actor_name)
        return sid if sid in self.box_ids else None

    async def stop_streams(self) -> None:
        for task in self.stream_tasks:
            task.cancel()
        await asyncio.gather(*self.stream_tasks, return_exceptions=True)
        self.stream_tasks.clear()
        if self.ego_frame is not None:
            self.ego_frame.close()
            self.ego_frame = None

    # -- time ------------------------------------------------------------------------------------

    async def start_fixed_step(self) -> None:
        """Run the sim in Fixed Step: every frame advances exactly 1/step_hz of sim time, however long
        it took to render, and the game thread waits for each frame's sensor data. So every sensor at
        the step rate captures on every step, in lockstep, and sim time is exact. The sim runs as fast
        as it can render -- slower than real time with this rig, which costs nothing but wall time."""
        try:
            await tc.set_time_mode(time_mode=Time.TM_FIXED_STEP)
            await tc.set_sim_steps_per_second(sim_steps_per_second=self.args.step_hz)
            await tc.play()
        except Exception as exc:
            print(f"  ! Fixed Step is unavailable ({exc.__class__.__name__}: {exc}).\n"
                  f"    Tempo's time control needs ATempoWorldSettings in the level. Run Scripts/Setup.sh\n"
                  f"    (or Scripts/ConfigureProject.sh), then re-package. Continuing in Wall Clock.")
            self.fixed_step = False
            return
        print(f"  Fixed Step: {self.args.step_hz} steps/s, {1.0 / self.args.step_hz:.3f} s of sim time per "
              f"frame; sensors capture on every step.")

    async def restore_time(self) -> None:
        """Put a sim the client didn't launch back in Wall Clock."""
        if self.fixed_step and not self.launched:
            try:
                await tc.set_time_mode(time_mode=Time.TM_WALL_CLOCK)
            except Exception:
                pass

    # -- background ------------------------------------------------------------------------------

    async def _refresh_labels(self, period_s: float = 0.5) -> None:
        """Keep the instance -> class map and the actor -> class map current. A thing labeled since
        the last refresh reads as unlabeled in the derived semantic image until the next one."""
        while True:
            try:
                if self.remap is not None:
                    await self.remap.refresh()
                await self.actor_labels.refresh()
            except Exception as exc:
                print(f"  [labels] label map refresh failed: {exc}")
            await asyncio.sleep(period_s)

    async def _stop_at_sim_time(self, end: float) -> None:
        while (await tc.get_sim_time()).sim_time < end:
            await asyncio.sleep(0.5)
        self.stop.set()

    async def _report(self, period_s: float = 30.0) -> None:
        while True:
            await asyncio.sleep(period_s)
            drops = {k: v.dropped for k, v in STATS.items() if v.dropped}
            if drops:
                print(f"  [streams] dropped so far (client behind): {drops}")
            if self.recorder:
                self.recorder.flush_meta()

    # -- run -------------------------------------------------------------------------------------

    async def run(self) -> None:
        level = await wait_for_sim()
        print(f"  Connected. Level: {level}")
        if not self.args.viewport:
            # The sensors render offscreen either way; the game's own window is GPU time they could
            # have. Turned back on at exit unless the client launched the sim (and so stops it).
            await tc.set_main_viewport_render_enabled(enabled=False)
            self.viewport_disabled = True
            print("  Main viewport rendering off (--viewport keeps it on).")
        if self.fixed_step:
            await self.start_fixed_step()
        if self.args.pipelined:
            await ts.set_pipelined_rendering_enabled(enabled=True)
            print("  Pipelined rendering on.")
        if self.args.scalability:
            level = getattr(TempoCorePb, f"ES_{self.args.scalability.upper()}")
            await tc.set_engine_scalability(scalability=level)
            print(f"  Engine scalability: {self.args.scalability}.")
        if self.args.sun_angle is not None or self.args.night:
            await lighting.apply(sun_angle_deg=self.args.sun_angle, night=self.args.night)
        await self.labels.install()
        self._spawn(self.labels.run_mesh_sync(), "label_sync", self.background)
        self._spawn(self._refresh_labels(), "label_maps", self.background)
        self._spawn(self._report(), "report", self.background)
        if self.logging:
            self.start_viewer()
        if self.args.duration_s > 0:
            asyncio.get_running_loop().call_later(self.args.duration_s, self.stop.set)

        lost_egos = []
        try:
            while not self.stop.is_set():
                # Finding a car can take a while (traffic waits at lights); a stop interrupts it.
                adopt_task = asyncio.create_task(self.adopt_and_mount(exclude=lost_egos))
                stop_task = asyncio.create_task(self.stop.wait())
                await asyncio.wait({adopt_task, stop_task}, return_when=asyncio.FIRST_COMPLETED)
                stop_task.cancel()
                if not adopt_task.done():
                    adopt_task.cancel()
                    await asyncio.gather(adopt_task, return_exceptions=True)
                    break
                adopt_task.result()
                if self.sim_time_at_start is None:
                    self.sim_time_at_start = (await tc.get_sim_time()).sim_time
                    if self.args.sim_duration_s > 0:
                        self._spawn(self._stop_at_sim_time(self.sim_time_at_start + self.args.sim_duration_s),
                                    "sim_duration", self.background)
                segment_sim = (await tc.get_sim_time()).sim_time
                segment_wall = time.monotonic()
                self.start_streams()
                # Leave a stopped ego only for a car that is moving (another stopped one would
                # just restart the wait), and never for one already lost.
                current = self.ego.name
                watch = ego_mod.EgoWatch(
                    self.ego, max_stopped_s=self.args.max_stopped_s,
                    has_alternative=lambda: ego_mod.has_moving_candidate(
                        self.catalog, self.args.vehicle, exclude=[*lost_egos, current]))
                watch_task = asyncio.create_task(watch.run())
                stop_task = asyncio.create_task(self.stop.wait())
                await asyncio.wait({watch_task, stop_task}, return_when=asyncio.FIRST_COMPLETED)
                watch_task.cancel()
                stop_task.cancel()
                await self.stop_streams()
                # Count only time spent streaming: while a new car is found and mounted, nothing
                # renders, so sim time runs cheaply ahead and would flatter the real-time factor.
                self.streaming_wall += time.monotonic() - segment_wall
                try:
                    self.streaming_sim += (await tc.get_sim_time()).sim_time - segment_sim
                except Exception:
                    pass
                if watch.lost.is_set() and not self.stop.is_set():
                    print(f"  Lost the ego ({watch.reason}); adopting another car.")
                    lost_egos.append(self.ego.name)
                    try:
                        # A car still in the world (stopped, rather than released by Mass) keeps
                        # the rig and the ego label otherwise.
                        await ego_mod.release(self.ego, {s.name for s in self.mounted.sensors})
                    except Exception:
                        pass
        finally:
            await self.shutdown()

    async def shutdown(self) -> None:
        await self.stop_streams()
        for task in self.background:
            task.cancel()
        await asyncio.gather(*self.background, return_exceptions=True)
        if self.recorder:
            self.recorder.close()
        sim_elapsed = None
        if self.sim_time_at_start is not None:
            try:
                sim_elapsed = (await tc.get_sim_time()).sim_time - self.sim_time_at_start
            except Exception:
                pass
        if self.viewport_disabled and not self.launched:
            try:
                await tc.set_main_viewport_render_enabled(enabled=True)
            except Exception:
                pass
        await self.restore_time()
        if self.args.pipelined and not self.launched:
            try:
                await ts.set_pipelined_rendering_enabled(enabled=False)
            except Exception:
                pass
        print(self.throughput_report(sim_elapsed))
        if self.args.coverage:
            print(self.labels.coverage_report())

    def throughput_report(self, sim_elapsed: Optional[float] = None) -> str:
        """What each stream delivered per wall-clock second since streaming began (the collection
        rate), and how fast sim time ran against the wall clock."""
        if self.streaming_since is None or self.streaming_wall <= 0:
            return "  No streams ran."
        # Rates are over the time spent streaming, not handovers between cars.
        elapsed = self.streaming_wall
        mode = f"Fixed Step at {self.args.step_hz} steps/s" if self.fixed_step else "Wall Clock"
        header = (f"  {mode}. While streaming: {self.streaming_sim:.1f} s of sim time in {elapsed:.0f} s of "
                  f"wall time (real-time factor {self.streaming_sim / elapsed:.2f}).")
        if sim_elapsed is not None:
            total = time.monotonic() - self.streaming_since
            header += (f" Overall, handovers included: {sim_elapsed:.1f} s of sim time in {total:.0f} s.")
        received, dropped = Counter(), Counter()
        for label, stats in STATS.items():
            parts = label.split(":")
            if len(parts) < 3:          # ego / ground truth
                continue
            key = f"{parts[-2]} {parts[-1]}"
            received[key] += stats.received
            dropped[key] += stats.dropped
        lines = [header, f"  Throughput over {elapsed:.0f} s of wall time (messages received per second):"]
        for key in sorted(received):
            name, kind = key.split(" ")
            if kind == "lidar":
                # The lidar's stream is counted in whole revolutions (loggers.lidar._revolutions).
                revs = self.revolutions.get(name, 0)
                lines.append(f"    {name:<14} lidar   {revs / elapsed:6.2f} scans/s  ({received[key]} scans, "
                             f"{dropped[key]} dropped by the client)")
            else:
                lines.append(f"    {name:<14} {kind:<7} {received[key] / elapsed:6.2f} frames/s "
                             f"({received[key]} frames, {dropped[key]} dropped by the client)")
        return "\n".join(lines)
