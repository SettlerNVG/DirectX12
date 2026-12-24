from math import sin, tau

from aid_engine import Behavior


class PulseColor(Behavior):
    editor_fields = {"frequency": 1.0}

    def on_start(self):
        self.phase = 0.0

    def on_update(self, dt):
        self.phase = (self.phase + dt * self.fields["frequency"]) % 1.0
        green = 0.55 + 0.35 * sin(tau * self.phase)
        self.engine.set_color(self.entity, (0.9, green, 0.95, 1.0))
