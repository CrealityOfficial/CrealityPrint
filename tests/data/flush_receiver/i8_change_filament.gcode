{if toolchange_count > 1 }
G2 Z{z_after_toolchange + 0.4} I0.86 J0.86 P1 F10000

{if enable_prime_tower}
G1 X{wipe_tower_x + prime_tower_width/2} Y{wipe_tower_y - 1.5} F24000
{else}
SET_VELOCITY_LIMIT ACCEL=5000 ACCEL_TO_DECEL=5000
G1 X277 Y130 F18888
{endif}

G1 E-3 F600
T[next_extruder]
{endif}


{if !enable_prime_tower}
;enable_prime_tower = [enable_prime_tower]
;flush_length_1=[flush_length_1]
;flush_length_2=[flush_length_2]
;flush_length_3=[flush_length_3]
;flush_length_4=[flush_length_4]
;flush_length_5=[flush_length_5]


{if flush_length_1 > 1}
;flush_length_1=[flush_length_1]
; FLUSH_START
M106 S70
{if flush_length_2 > 1}
M104 S[nozzle_temperature_range_high[next_extruder]]
{else}
M104 S[new_filament_temp]
{endif}
{if flush_length_1 > 32}
G1 F60
M400
G1 E10 F{old_filament_e_feedrate}
G1 E{(flush_length_1 - 10) * 0.02} F60
G1 E{(flush_length_1 - 10) * 0.23} F{old_filament_e_feedrate}
G1 E{(flush_length_1 - 10) * 0.02} F60
G1 E{(flush_length_1 - 10) * 0.23} F{new_filament_e_feedrate}
G1 E{(flush_length_1 - 10) * 0.02} F60
G1 E{(flush_length_1 - 10) * 0.23} F{new_filament_e_feedrate}
G1 E{(flush_length_1 - 10) * 0.02} F60
G1 E{(flush_length_1 - 10) * 0.23} F{new_filament_e_feedrate}
{else}
G1 E{flush_length_1} F{old_filament_e_feedrate}
{endif}
{else}
M104 S[new_filament_temp]
{endif}

M400
M106 S255
G4 P2500
M106 S30
G1 E-[old_retract_length_toolchange] F1800
; FLUSH_END

; WIPE
SET_VELOCITY_LIMIT ACCEL=10000 ACCEL_TO_DECEL=10000
G0 X268 F24000 
G0 X277 F2400 
G0 X268 F24000 
G0 X277 F2400 

{if flush_length_2 > 1}
;flush_length_2=[flush_length_2]
; FLUSH_START
{if flush_length_3 < 1}
M104 S[new_filament_temp]
{endif}
SET_VELOCITY_LIMIT ACCEL=5000 ACCEL_TO_DECEL=5000
M106 S70
G1 F60
M400
G1 E{flush_length_2 * 0.18 + old_retract_length_toolchange} F{new_filament_e_feedrate}
G1 E{flush_length_2 * 0.02} F60
G1 E{flush_length_2 * 0.18} F{new_filament_e_feedrate}
G1 E{flush_length_2 * 0.02} F60
G1 E{flush_length_2 * 0.18} F{new_filament_e_feedrate}
G1 E{flush_length_2 * 0.02} F60
G1 E{flush_length_2 * 0.18} F{new_filament_e_feedrate}
G1 E{flush_length_2 * 0.02} F60
G1 E{flush_length_2 * 0.18} F{new_filament_e_feedrate}
G1 E{flush_length_2 * 0.02} F60

M400
M106 S255
G4 P2500
M106 S30
G1 E-[new_retract_length_toolchange] F1800
; FLUSH_END

; WIPE
SET_VELOCITY_LIMIT ACCEL=10000 ACCEL_TO_DECEL=10000
G0 X268 F24000 
G0 X277 F2400 
G0 X268 F24000 
G0 X277 F2400 
{endif}

{if flush_length_3 > 1}
;flush_length_3=[flush_length_3]
; FLUSH_START
{if flush_length_4 < 1}
M104 S[new_filament_temp]
{endif}
SET_VELOCITY_LIMIT ACCEL=5000 ACCEL_TO_DECEL=5000
M106 S70
G1 F60
M400
G1 E{flush_length_3 * 0.18 + new_retract_length_toolchange} F{new_filament_e_feedrate}
G1 E{flush_length_3 * 0.02} F60
G1 E{flush_length_3 * 0.18} F{new_filament_e_feedrate}
G1 E{flush_length_3 * 0.02} F60
G1 E{flush_length_3 * 0.18} F{new_filament_e_feedrate}
G1 E{flush_length_3 * 0.02} F60
G1 E{flush_length_3 * 0.18} F{new_filament_e_feedrate} 
G1 E{flush_length_3 * 0.02} F60
G1 E{flush_length_3 * 0.18} F{new_filament_e_feedrate}
G1 E{flush_length_3 * 0.02} F60

M400
M106 S255
G4 P2500
M106 S30
G1 E-[new_retract_length_toolchange] F1800
; FLUSH_END

; WIPE
SET_VELOCITY_LIMIT ACCEL=10000 ACCEL_TO_DECEL=10000
G0 X268 F24000 
G0 X277 F2400 
G0 X268 F24000 
G0 X277 F2400 
{endif}

{if flush_length_4 > 1}
;flush_length_4=[flush_length_4]
; FLUSH_START
{if flush_length_5 < 1}
M104 S[new_filament_temp]
{endif}
SET_VELOCITY_LIMIT ACCEL=5000 ACCEL_TO_DECEL=5000
M106 S70
G1 F60
M400
G1 E{flush_length_4 * 0.18 + new_retract_length_toolchange} F{new_filament_e_feedrate}
G1 E{flush_length_4 * 0.02} F60
G1 E{flush_length_4 * 0.18} F{new_filament_e_feedrate} 
G1 E{flush_length_4 * 0.02} F60
G1 E{flush_length_4 * 0.18} F{new_filament_e_feedrate} 
G1 E{flush_length_4 * 0.02} F60
G1 E{flush_length_4 * 0.18} F{new_filament_e_feedrate}  
G1 E{flush_length_4 * 0.02} F60
G1 E{flush_length_4 * 0.18} F{new_filament_e_feedrate} 
G1 E{flush_length_4 * 0.02} F60

M400
M106 S255
G4 P2500
M106 S30
G1 E-[new_retract_length_toolchange] F1800
; FLUSH_END

; WIPE
SET_VELOCITY_LIMIT ACCEL=10000 ACCEL_TO_DECEL=10000
G0 X268 F24000 
G0 X277 F2400 
G0 X268 F24000 
G0 X277 F2400 
{endif}

{if flush_length_5 > 1}
;flush_length_5=[flush_length_5]
; FLUSH_START
M104 S[new_filament_temp]
SET_VELOCITY_LIMIT ACCEL=5000 ACCEL_TO_DECEL=5000
M106 S70
G1 F60
M400
G1 E{flush_length_5 * 0.18 + new_retract_length_toolchange} F{new_filament_e_feedrate}
G1 E{flush_length_5 * 0.02} F60
G1 E{flush_length_5 * 0.18} F{new_filament_e_feedrate}
G1 E{flush_length_5 * 0.02} F60
G1 E{flush_length_5 * 0.18} F{new_filament_e_feedrate}
G1 E{flush_length_5 * 0.02} F60
G1 E{flush_length_5 * 0.18} F{new_filament_e_feedrate}
G1 E{flush_length_5 * 0.02} F60
G1 E{flush_length_5 * 0.18} F{new_filament_e_feedrate} 
G1 E{flush_length_5 * 0.02} F60

M400
M106 S255
G4 P2500
M106 S30
G1 E-[new_retract_length_toolchange] F1800
; FLUSH_END

; WIPE
SET_VELOCITY_LIMIT ACCEL=10000 ACCEL_TO_DECEL=10000
G0 X268 F24000 
G0 X277 F2400 
G0 X268 F24000 
G0 X277 F2400 
{endif}

SET_VELOCITY_LIMIT ACCEL=5000 ACCEL_TO_DECEL=5000
{endif}