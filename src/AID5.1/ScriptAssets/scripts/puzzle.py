from math import hypot

from aid_engine import Behavior


DOOR_TIME_MULTIPLIER = 1.0
signals = []
__preserve_on_reload__ = ("signals",)


class Player(Behavior):
    editor_fields = {
        "move_speed": 5.0,
        "door_seconds": 5.0,
        "plate_radius": 1.1,
        "trap_radius": 1.45,
        "exit_radius": 1.15,
        "require_key": True,
    }

    def on_start(self):
        self.start = self.engine.position(self.entity)
        self.plate = self.engine.find("Pressure Plate")
        self.door = self.engine.find("Door")
        self.trap = self.engine.find("Trap Trigger")
        self.exit = self.engine.find("Exit Trigger")
        if None in (self.start, self.plate, self.door, self.trap, self.exit):
            raise RuntimeError("Puzzle requires a player, plate, door, trap and exit")
        self.closed = self.engine.position(self.door)
        self.engine.spawn("key", (-3.0, self.start[1], -4.5))
        self.has_key = False
        self.door_timer = 0.0
        self.plate_occupied = False
        self.trap_occupied = False
        self.spikes = None
        self.hits = 0
        self.won = False

    def on_update(self, dt):
        if self.won:
            return
        engine = self.engine
        dt = min(dt, 0.05)
        for signal in signals:
            if signal == "key":
                self.has_key = True
            elif signal == "hit":
                self.hits += 1
                engine.set_position(self.entity, self.start)
        signals.clear()

        self.door_timer = max(0.0, self.door_timer - dt)
        self.move(dt)

        on_plate = engine.near(self.plate, "Player", self.fields["plate_radius"]) == self.entity
        if on_plate and not self.plate_occupied and (self.has_key or not self.fields["require_key"]):
            self.door_timer = self.fields["door_seconds"] * DOOR_TIME_MULTIPLIER
        self.plate_occupied = on_plate
        engine.set_color(self.plate, (0.38, 1.0, 0.78, 1.0) if on_plate else (1.0, 0.86, 0.65, 1.0))
        x, y, z = self.closed
        engine.set_position(self.door, (x, y + 2.25 if self.door_timer > 0 else y, z))

        in_trap = engine.near(self.trap, "Player", self.fields["trap_radius"]) == self.entity
        if in_trap and not self.trap_occupied and (self.spikes is None or not engine.alive(self.spikes)):
            tx, _, tz = engine.position(self.trap)
            self.spikes = engine.spawn("spikes", (tx, self.start[1], tz))
        self.trap_occupied = in_trap

        if engine.near(self.exit, "Player", self.fields["exit_radius"]) == self.entity:
            self.won = True
            engine.set_status(f"Exit reached! Trap hits: {self.hits}. Stop / Play to retry.")
        else:
            key = "collected" if self.has_key else "required" if self.fields["require_key"] else "optional"
            engine.set_status(f"Arrows: move   |   Key: {key}   |   Door: {self.door_timer:.1f} s   |   Trap hits: {self.hits}")

    def move(self, dt):
        engine = self.engine
        dx = engine.key_down("right") - engine.key_down("left")
        dz = engine.key_down("up") - engine.key_down("down")
        length = hypot(dx, dz)
        if not length:
            return
        step = self.fields["move_speed"] * dt / length
        x, y, z = engine.position(self.entity)
        next_x = max(-5.3, min(5.3, x + dx * step))
        next_z = max(-8.6, min(8.6, z + dz * step))
        # A closed door blocks the middle line. The opening is wide enough for the player.
        if (z < 0 <= next_z or next_z < 0 <= z) and (abs(next_x) > 1.35 or self.door_timer <= 0):
            next_z = z
        engine.set_position(self.entity, (next_x, y, next_z))


class KeyPickup(Behavior):
    editor_fields = {"pickup_radius": 0.95}

    def on_update(self, dt):
        if self.engine.near(self.entity, "Player", self.fields["pickup_radius"]) is not None:
            signals.append("key")
            self.engine.destroy(self.entity)


class SpikeTrap(Behavior):
    editor_fields = {
        "hit_radius": 0.95,
        "warning_seconds": 0.25,
        "duration": 1.65,
    }

    def on_start(self):
        self.age = 0.0

    def on_update(self, dt):
        self.age += min(dt, 0.05)
        if self.age >= self.fields["warning_seconds"]:
            self.engine.set_color(self.entity, (1.0, 0.12, 0.08, 1.0))
            if self.engine.near(self.entity, "Player", self.fields["hit_radius"]) is not None:
                signals.append("hit")
                self.engine.destroy(self.entity)
                return
        if self.age >= self.fields["duration"]:
            self.engine.destroy(self.entity)
