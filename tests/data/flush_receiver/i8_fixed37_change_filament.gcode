{if toolchange_count > 1}
{if enable_prime_tower}
T[next_extruder]
{if new_filament_temp >= old_filament_temp - 5 && new_filament_temp <= old_filament_temp + 5}
M104 S[new_filament_temp]
{else}
M109 S[new_filament_temp]
{endif}
{else}
{if position[1] - 5 >= 0 && position[1] + 5 <= 260}
G2 Z{z_after_toolchange + 0.4} I0.86 J0.86 P1 F30000
{else}
{if position[1] + 5 <= 260}
G1 Y{position[1] + 5} Z{z_after_toolchange + 0.4} F30000
{else}
G1 Y{position[1] - 5} Z{z_after_toolchange + 0.4} F30000
{endif}
{endif}
SET_VELOCITY_LIMIT ACCEL=10000 ACCEL_TO_DECEL=10000
G0 X266 F30000
G0 X277 F2400
T[next_extruder]

M83
; FLUSH_START
SET_VELOCITY_LIMIT ACCEL=5000 ACCEL_TO_DECEL=5000
M106 S70
; Use the new filament printing temperature
{if new_filament_temp >= old_filament_temp - 5 && new_filament_temp <= old_filament_temp + 5}
M104 S[new_filament_temp]
{else}
M109 S[new_filament_temp]
{endif}

M400
G1 E10 F{new_filament_e_feedrate * 0.3}
G1 E27 F{new_filament_e_feedrate * 0.8}

M400
G1 E-[new_retract_length_toolchange] F1800
M106 S200
{if filament_type[previous_extruder] == "PETG"}
G4 P2500
{else}
G4 P2000
{endif}
M106 S70

; FLUSH_END

; WIPE
SET_VELOCITY_LIMIT ACCEL=10000 ACCEL_TO_DECEL=10000
G0 X266 F30000
G0 X277 F2400
G0 X266 F30000
G0 X277 F2400
G0 X266 F30000

SET_VELOCITY_LIMIT ACCEL=5000 ACCEL_TO_DECEL=5000
{endif}
{endif}
