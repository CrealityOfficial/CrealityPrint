{if toolchange_count > 1}
{if position[1] >= 0 && position[1] + 5 <= 260}
G1 Y{position[1] + 5} Z{z_after_toolchange + 0.4} F30000
{else}
{if position[1]<= 260 && position[1] - 5 > 0}
G1 Y{position[1] - 5} Z{z_after_toolchange + 0.4} F30000
{else}
G2 Z{z_after_toolchange + 0.4} I0.86 J0.86 P1 F30000 
{endif}
{endif}
{if enable_prime_tower}
G1 E-3 F2400
{if next_extruder % 4 == 0}
G1 X{wipe_tower_x + 2.0 + (prime_tower_width - 4.0) * 0.125} Y{wipe_tower_y + 4.0} F30000
{elsif next_extruder % 4 == 1}
G1 X{wipe_tower_x + 2.0 + (prime_tower_width - 4.0) * 0.375} Y{wipe_tower_y + 6.0} F30000
{elsif next_extruder % 4 == 2}
G1 X{wipe_tower_x + 2.0 + (prime_tower_width - 4.0) * 0.625} Y{wipe_tower_y + 8.0} F30000
{else} ; %4 ==3
G1 X{wipe_tower_x + 2.0 + (prime_tower_width - 4.0) * 0.875} Y{wipe_tower_y + 10.0} F30000
{endif}
G1 Z{z_after_toolchange + 0.15} F3000
T[next_extruder]
{else}
G2 Z{z_after_toolchange + 0.4} I0.86 J0.86 P1 F10000
SET_VELOCITY_LIMIT ACCEL=10000 ACCEL_TO_DECEL=10000
G0 X266 F30000
G0 X277 F2400
T[next_extruder]
{endif}
{endif}

{if !enable_prime_tower}
M83
; FLUSH_START
SET_VELOCITY_LIMIT ACCEL=5000 ACCEL_TO_DECEL=5000
M106 S70
; Use the new filament printing temperature
M104 S[new_filament_temp]

M400

; Stage 1: slow flush, 3 mm at 1 mm/s
G1 E3 F60
; Stage 2: remaining length at 80% filament feedrate
; Minimum total flush length: 40 mm
{if flush_length_1 + flush_length_2 + flush_length_3 + flush_length_4 + flush_length_5 > 40}
G1 E{flush_length_1 + flush_length_2 + flush_length_3 + flush_length_4 + flush_length_5 - 10} F{new_filament_e_feedrate * 0.8}
{else}
G1 E37 F{new_filament_e_feedrate * 0.8}
{endif}

M400
M106 S200
G4 P2000
M106 S70
G1 E-[new_retract_length_toolchange] F1800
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