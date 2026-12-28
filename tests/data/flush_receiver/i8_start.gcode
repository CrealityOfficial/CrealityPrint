M140 S0
M104 S0 
START_PRINT EXTRUDER_TEMP=[nozzle_temperature_initial_layer] BED_TEMP=[bed_temperature_initial_layer_single]
T[initial_no_support_extruder]
M104 S[nozzle_temperature_initial_layer]
M83
G1 Y0 F12000
G1 X150 F30000
G1 Z0.2 F600
G1 X120 Y0 E15 F{filament_max_volumetric_speed[initial_extruder]/0.3*60*0.1}
G1 X115 E.3742  F{outer_wall_volumetric_speed/(0.3*0.5)/4*60}
G1 X110 E.3742  F{outer_wall_volumetric_speed/(0.3*0.5)*60}
G1 X105 E.3742  F{outer_wall_volumetric_speed/(0.3*0.5)/4*60}
G1 X100 E.3742  F{outer_wall_volumetric_speed/(0.3*0.5)*60}
G1 X95 E.3742  F{outer_wall_volumetric_speed/(0.3*0.5)/4*60}
G91
G1 X-1 Z-0.3
G1 X-4
G92 E0
