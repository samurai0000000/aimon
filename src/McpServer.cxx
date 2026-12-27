/*
 * McpServer.cxx
 *
 * Copyright (C) 2026, Charles Chiou
 */

#include "McpServer.hxx"
#include "DynamicToolRegistry.hxx"
#include "TcpGateway.hxx"
#include "TaskRegistry.hxx"
#include "InsightEngine.hxx"
#include "EdaBridge.hxx"
#include "EdaAccelerators.hxx"
#include "Version.hxx"
#include <iostream>
#include <fstream>
#include <sstream>
#include <iomanip>
#include <algorithm>
#include <cstdio>
#include <ctime>

namespace aimon {

namespace {

struct EdaToolDescriptor {
    const char* name;
    const char* component; // "accelerators" | "kicad" | "freecad" | "easyeda"
    const char* description;
    nlohmann::json properties;
    std::vector<std::string> required;
};

std::vector<EdaToolDescriptor> getEdaToolDescriptors() {
    return {
        // 1..7: Local CPU Algorithmic Accelerators
        {
            "eda_calc_schematic_layout",
            "accelerators",
            "Sugiyama layered schematic placement + 50-mil (1.27 mm) A* orthogonal wire router (outputs symbols[] & wires[]).",
            {
                {"components", {{"type", "array"}, {"description", "List of schematic components ({ref, lib_id, value, pins[]})"}}},
                {"nets", {{"type", "array"}, {"description", "List of net connectivity definitions ({name, pins[]})"}}},
                {"grid_mils", {{"type", "integer"}, {"description", "Grid spacing in mils (default: 50)"}}}
            },
            {}
        },
        {
            "eda_calc_pcb_placement",
            "accelerators",
            "Simulated annealing + HPWL force-directed non-overlapping PCB floorplanner (outputs placements[] with zero courtyard overlap).",
            {
                {"board", {{"type", "object"}, {"description", "Board dimensions ({width_mm, height_mm, clearance_mm})"}}},
                {"components", {{"type", "array"}, {"description", "Footprints to place ({ref, width_mm, height_mm, fixed, x_mm, y_mm})"}}},
                {"nets", {{"type", "array"}, {"description", "Netlist connections for HPWL wirelength minimization"}}}
            },
            {}
        },
        {
            "eda_calc_pcb_autoroute",
            "accelerators",
            "PathFinder negotiated-congestion N-layer (2/4/6-layer EasyEDA/KiCad) 45-degree A* PCB trace & via router with obstacle-complete pad/keepout/pour avoidance, incremental existing_tracks/existing_vias, and multi-pass rip-up-and-reroute. Live mode: from_active_pcb reads the open EasyEDA Pro PCB, routes only nets the connectivity audit reports open, and apply_to_pcb commits tracks/vias with post-route audit closure.",
            {
                {"board", {{"type", "object"}, {"description", "Board outline and routing grid settings ({width_mm, height_mm, layers, layer_style})"}}},
                {"nets", {{"type", "array"}, {"description", "Nets with pad coordinates ({name, width_mm, clearance_mm, pads[]}); in live mode an optional array of net-name strings restricting which open nets are routed"}}},
                {"all_pads", {{"type", "array"}, {"description", "Optional foreign/all PCB pads ({net, x_mm, y_mm, w_mm, h_mm, rotation_deg, layer})"}}},
                {"obstacles", {{"type", "array"}, {"description", "Keepout or obstacle rectangles"}}},
                {"keepouts", {{"type", "array"}, {"description", "Keepout regions ({layer, x_min, y_min, x_max, y_max, clearance_mm})"}}},
                {"pours", {{"type", "array"}, {"description", "Foreign copper pour polygons/bboxes ({net, layer, polygon, x_min, y_min, x_max, y_max})"}}},
                {"zones", {{"type", "array"}, {"description", "Alias for copper pours ({net, layer, polygon, x_min, y_min, x_max, y_max})"}}},
                {"existing_tracks", {{"type", "array"}, {"description", "Existing routed tracks for incremental routing"}}},
                {"existing_vias", {{"type", "array"}, {"description", "Existing vias for incremental routing"}}},
                {"max_ripup_passes", {{"type", "integer"}, {"description", "Maximum rip-up-and-reroute passes (default: 4)"}}},
                {"from_active_pcb", {{"type", "boolean"}, {"default", false}, {"description", "Live mode: read pads/tracks/vias/outline from the active EasyEDA Pro PCB and route only nets the connectivity audit reports as unrouted"}}},
                {"pcb_state", {{"type", "object"}, {"description", "Offline live-mode input: an easyeda_inspect_pcb-shaped state ({units, pads, tracks, vias, board_outline}); with apply_to_pcb the routed state is returned instead of mutating EasyEDA"}}},
                {"apply_to_pcb", {{"type", "boolean"}, {"default", false}, {"description", "Live mode: commit routed tracks/vias to the PCB (refused when the router reports DRC violations unless allow_drc_violations)"}}},
                {"engine", {{"type", "string"}, {"default", "auto"}, {"description", "Live mode routing engine: auto (C++ router, optional native_first), easyeda_native (EasyEDA Pro built-in auto-router), or cpp_steiner"}}},
                {"native_first", {{"type", "boolean"}, {"default", false}, {"description", "With engine=auto, trigger the EasyEDA Pro native auto-router first, then close remaining open nets with the C++ router"}}},
                {"native_timeout_ms", {{"type", "integer"}, {"default", 120000}, {"description", "Native auto-router completion timeout in ms (clamped 5000..600000)"}}},
                {"respect_board_outline", {{"type", "boolean"}, {"default", true}, {"description", "Convert board outline segments into routing keepouts (default: true)"}}},
                {"allow_drc_violations", {{"type", "boolean"}, {"default", false}, {"description", "Commit routes even when the router reports DRC violations (default: false)"}}},
                {"pcb_uuid", {{"type", "string"}, {"description", "Optional PCB document UUID forwarded to every live inspect/edit call (the plugin opens that PCB document before operating)"}}},
                {"track_width_mm", {{"type", "number"}, {"description", "Default track width in mm"}}},
                {"clearance_mm", {{"type", "number"}, {"description", "Default copper clearance in mm"}}},
                {"via_diameter_mm", {{"type", "number"}, {"description", "Via pad diameter in mm"}}},
                {"via_drill_mm", {{"type", "number"}, {"description", "Via drill diameter in mm"}}},
                {"grid_step_mm", {{"type", "number"}, {"description", "Routing grid step in mm"}}}
            },
            {}
        },
        {
            "eda_calc_pcb_connectivity_audit",
            "accelerators",
            "3D layer-aware Union-Find PCB physical connectivity, copper pour/zone polygon & bbox union, broken net island, dangling track, unassigned pad, IC decoupling distance & multi-sheet schematic-PCB sync auditor.",
            {
                {"pads", {{"type", "array"}, {"description", "PCB pads ({id, ref, pad, net, x, y, layer, size_x, size_y, hole_diameter})"}}},
                {"tracks", {{"type", "array"}, {"description", "PCB track segments ({id, net, layer, x1, y1, x2, y2, width})"}}},
                {"vias", {{"type", "array"}, {"description", "PCB vias ({id, net, x, y, diameter, drill})"}}},
                {"pours", {{"type", "array"}, {"description", "Copper pour polygons/bboxes ({id, net, layer, polygon, x_min, y_min, x_max, y_max})"}}},
                {"zones", {{"type", "array"}, {"description", "Alias for copper pours ({id, net, layer, polygon, x_min, y_min, x_max, y_max})"}}},
                {"schematic_components", {{"type", "array"}, {"description", "Optional schematic components for parity check"}}},
                {"pcb_components", {{"type", "array"}, {"description", "Optional PCB components for parity check"}}},
                {"max_decoupling_distance_mm", {{"type", "number"}, {"description", "Maximum allowed distance in mm from IC power pin to decoupling capacitor pad on same net (default: 5.0)"}}}
            },
            {}
        },
        {
            "eda_calc_electrical_synth",
            "accelerators",
            "E24/E96/JLCPCB-Basic divider/filter solver, IPC-2152 trace/via sizing, microstrip impedance & power/thermal budget.",
            {
                {"mode", {{"type", "string"}, {"description", "Solver mode: voltage_divider, rc_filter, trace_ipc2152, microstrip_z0, or power_budget"}}},
                {"vin", {{"type", "number"}, {"description", "Input voltage (V)"}}},
                {"vout_target", {{"type", "number"}, {"description", "Target output voltage (V)"}}},
                {"cutoff_hz", {{"type", "number"}, {"description", "Target filter cutoff frequency (Hz)"}}},
                {"current_a", {{"type", "number"}, {"description", "Trace current in Amperes (A)"}}}
            },
            {}
        },
        {
            "cad_calc_robot_kinematics_statics",
            "accelerators",
            "DH/URDF forward/inverse kinematics, gravity/payload joint torque budget, servo safety factor & CoM support-polygon margin.",
            {
                {"joints", {{"type", "array"}, {"description", "Kinematic chain joint definitions ({name, a_mm, d_mm, alpha_deg, theta_deg, mass_kg, stall_torque_nm})"}}},
                {"payload_kg", {{"type", "number"}, {"description", "End-effector payload mass (kg)"}}},
                {"target_xyz_mm", {{"type", "array"}, {"description", "Optional IK target [x, y, z] in mm"}}},
                {"support_polygon_mm", {{"type", "array"}, {"description", "Support polygon 2D vertices [[x, y], ...]"}}}
            },
            {}
        },
        {
            "cad_calc_mechanism_synth",
            "accelerators",
            "Analytical involute gears, planetary sets (Zs + 2*Zp = Zr), GT2/HTD timing pulleys, 25T/24T servo splines & Grashof 4-bar linkages.",
            {
                {"mechanism_type", {{"type", "string"}, {"description", "Mechanism type: spur_gear, planetary, timing_pulley, servo_horn_spline, or four_bar"}}},
                {"module_mm", {{"type", "number"}, {"description", "Gear module in mm"}}},
                {"teeth_pinion", {{"type", "integer"}, {"description", "Pinion or sun gear tooth count"}}},
                {"teeth_gear", {{"type", "integer"}, {"description", "Driven gear or planet tooth count"}}},
                {"links_mm", {{"type", "array"}, {"description", "Four-bar link lengths [ground, crank, coupler, rocker] in mm"}}}
            },
            {}
        },
        {
            "cad_calc_print_orientation_dfm",
            "accelerators",
            "Spherical FDM build-orientation optimizer + anisotropic Z-layer tensile/bending stress, buckling & overhang analyzer.",
            {
                {"bbox_mm", {{"type", "array"}, {"description", "Part bounding box [x_mm, y_mm, z_mm]"}}},
                {"load_vector_n", {{"type", "array"}, {"description", "Principal mechanical load vector [fx, fy, fz] in Newtons"}}},
                {"cross_section_mm2", {{"type", "number"}, {"description", "Critical cross-sectional area in mm^2"}}},
                {"material", {{"type", "string"}, {"description", "Filament material: PLA, PETG, ABS, ASA, or PA-CF"}}}
            },
            {}
        },
        // 8..16: KiCad Tools (frog)
        {
            "kicad_search_library",
            "kicad",
            "Search KiCad .kicad_sym symbol libraries and .kicad_mod footprint libraries (returns lib_id, pin offsets, pad sizes).",
            {
                {"query", {{"type", "string"}, {"description", "Symbol or footprint search substring"}}},
                {"symbol_lib_dir", {{"type", "string"}, {"description", "Optional symbol library directory path"}}},
                {"footprint_lib_dir", {{"type", "string"}, {"description", "Optional footprint library directory path"}}}
            },
            {"query"}
        },
        {
            "kicad_inspect_project",
            "kicad",
            "Inspect .kicad_sch / .kicad_pcb components, pins, nets, board outline, footprints, and unrouted nets.",
            {
                {"schematic_path", {{"type", "string"}, {"description", "Path to .kicad_sch file"}}},
                {"pcb_path", {{"type", "string"}, {"description", "Path to .kicad_pcb file"}}}
            },
            {}
        },
        {
            "kicad_edit_schematic",
            "kicad",
            "Create or modify .kicad_sch symbols, power ports, net labels, and 50-mil grid-snapped orthogonal wires + auto-ERC.",
            {
                {"schematic_path", {{"type", "string"}, {"description", "Target .kicad_sch path"}}},
                {"operations", {{"type", "array"}, {"description", "List of schematic edit operations (add_component, add_wire, add_label, add_power_port)"}}},
                {"symbols", {{"type", "array"}, {"description", "Optional symbol placements directly from eda_calc_schematic_layout"}}},
                {"wires", {{"type", "array"}, {"description", "Optional wire segments directly from eda_calc_schematic_layout"}}}
            },
            {"schematic_path"}
        },
        {
            "kicad_sync_sch_to_pcb",
            "kicad",
            "Synchronize schematic netlist and .kicad_mod footprints from .kicad_sch into .kicad_pcb (or preview diff with dry_run: true).",
            {
                {"schematic_path", {{"type", "string"}, {"description", "Source .kicad_sch file path"}}},
                {"pcb_path", {{"type", "string"}, {"description", "Target .kicad_pcb file path"}}},
                {"dry_run", {{"type", "boolean"}, {"default", false}, {"description", "Preview pre-sync netlist/footprint diff without mutating .kicad_pcb (default: false)"}}}
            },
            {"schematic_path", "pcb_path"}
        },
        {
            "kicad_edit_pcb",
            "kicad",
            "Draw Edge.Cuts outline, place/rotate/flip footprints, add copper pour zones, and route tracks/vias in .kicad_pcb.",
            {
                {"pcb_path", {{"type", "string"}, {"description", "Target .kicad_pcb file path"}}},
                {"outline", {{"type", "object"}, {"description", "Board outline specification ({x_mm, y_mm, width_mm, height_mm})"}}},
                {"placements", {{"type", "array"}, {"description", "Component placements ({ref, x_mm, y_mm, rotation_deg, layer})"}}},
                {"tracks", {{"type", "array"}, {"description", "PCB trace segments ({net, layer, width_mm, x1_mm, y1_mm, x2_mm, y2_mm})"}}},
                {"vias", {{"type", "array"}, {"description", "PCB vias ({net, x_mm, y_mm, size_mm, drill_mm})"}}},
                {"zones", {{"type", "array"}, {"description", "Copper pour zones ({net, layer, x_mm, y_mm, width_mm, height_mm})"}}}
            },
            {"pcb_path"}
        },
        {
            "kicad_run_erc",
            "kicad",
            "Run KiCad Schematic Electrical Rules Check (kicad-cli sch erc) and return structured JSON violations.",
            {
                {"schematic_path", {{"type", "string"}, {"description", "Path to .kicad_sch file"}}}
            },
            {"schematic_path"}
        },
        {
            "kicad_run_drc",
            "kicad",
            "Run KiCad PCB Design Rules Check (kicad-cli pcb drc) with optional --schematic-parity.",
            {
                {"pcb_path", {{"type", "string"}, {"description", "Path to .kicad_pcb file"}}},
                {"schematic_parity", {{"type", "boolean"}, {"description", "Check schematic-to-PCB parity (default: true)"}}}
            },
            {"pcb_path"}
        },
        {
            "kicad_export_fab_pack",
            "kicad",
            "Export turnkey Gerbers, Excellon drill files, pick-and-place .pos/CPL, and BOM CSV.",
            {
                {"pcb_path", {{"type", "string"}, {"description", "Path to .kicad_pcb file"}}},
                {"schematic_path", {{"type", "string"}, {"description", "Optional path to .kicad_sch file for BOM export"}}},
                {"output_dir", {{"type", "string"}, {"description", "Output directory for fabrication package"}}}
            },
            {"pcb_path", "output_dir"}
        },
        {
            "kicad_export_step",
            "kicad",
            "Export 3D .step PCB assembly model (can be imported directly into FreeCAD robot enclosures).",
            {
                {"pcb_path", {{"type", "string"}, {"description", "Path to .kicad_pcb file"}}},
                {"output_path", {{"type", "string"}, {"description", "Target .step file path"}}}
            },
            {"pcb_path", "output_path"}
        },
        // 17..25: FreeCAD Robotics & 3D-Printing Tools (frog)
        {
            "freecad_live_status",
            "freecad",
            "Check live FreeCAD GUI attachment on AppPluginRelay (:3893), active .FCStd document, and available workbenches.",
            nlohmann::json::object(),
            {}
        },
        {
            "freecad_inspect_document",
            "freecad",
            "Inspect FreeCAD bodies, Spreadsheet parameters, bounding boxes, CoM, inertia tensor, hole axes, LCS frames, agentcad spec_validation contracts, and 3D boolean volumetric_diff.",
            {
                {"document_path", {{"type", "string"}, {"description", "Optional path to .FCStd document"}}},
                {"spec", {{"type", "object"}, {"description", "Optional agentcad verification contract ({expected_bbox_mm, bbox_tolerance_mm, expected_volume_mm3, volume_tolerance_pct, expected_holes_count, require_watertight_manifold})"}}},
                {"compare_previous", {{"type", "boolean"}, {"default", false}, {"description", "Compute 3D boolean volumetric_diff (shared/added/removed volume and IoU) against the previous CAD snapshot"}}},
                {"previous_snapshot", {{"type", "object"}, {"description", "Optional explicit baseline snapshot ({volume_mm3, bbox_mm}) for volumetric_diff comparison"}}}
            },
            {}
        },
        {
            "freecad_generate_cad",
            "freecad",
            "Author or modify parametric 3D robot bodies, joints, brackets, and gears in live FreeCAD GUI or .FCStd/.step (guarded by TNP & sandbox checks).",
            {
                {"document_path", {{"type", "string"}, {"description", "Target .FCStd or .step path"}}},
                {"script", {{"type", "string"}, {"description", "CSG / Part / PartDesign Python script (must not reference Face1..N, Edge1..N, Vertex1..N)"}}},
                {"primitives", {{"type", "array"}, {"description", "Declarative 3D primitive/feature list"}}},
                {"parts", {{"type", "array"}, {"description", "Multi-part declarative CSG specification list"}}}
            },
            {}
        },
        {
            "freecad_edit_parameters",
            "freecad",
            "Tune parametric Spreadsheet dimensions, joint clearances, and 3D-print tolerances and recompute the model.",
            {
                {"document_path", {{"type", "string"}, {"description", "Path to .FCStd document"}}},
                {"parameters", {{"type", "object"}, {"description", "Key-value map of parameter names to updated values"}}}
            },
            {"parameters"}
        },
        {
            "freecad_assemble_joint",
            "freecad",
            "Assemble robot links/PCBs along joint axes and sweep [min_deg..max_deg] for 3D collision and clearance verification.",
            {
                {"document_path", {{"type", "string"}, {"description", "Path to .FCStd assembly document"}}},
                {"parent_body", {{"type", "string"}, {"description", "Parent link/body name"}}},
                {"child_body", {{"type", "string"}, {"description", "Child link/body name"}}},
                {"min_deg", {{"type", "number"}, {"description", "Minimum joint sweep angle (deg)"}}},
                {"max_deg", {{"type", "number"}, {"description", "Maximum joint sweep angle (deg)"}}},
                {"step_deg", {{"type", "number"}, {"description", "Sweep angular step (deg)"}}}
            },
            {}
        },
        {
            "freecad_analyze_printability",
            "freecad",
            "Validate 3D-printability (manifold watertightness, non-manifold edges, minimum wall thickness, overhang angles, and optional agentcad spec_validation / volumetric_diff).",
            {
                {"document_path", {{"type", "string"}, {"description", "Path to .FCStd or mesh file"}}},
                {"min_wall_thickness_mm", {{"type", "number"}, {"description", "Minimum required wall thickness in mm"}}},
                {"max_overhang_deg", {{"type", "number"}, {"description", "Maximum unsupported overhang angle in degrees"}}},
                {"spec", {{"type", "object"}, {"description", "Optional agentcad verification contract ({expected_bbox_mm, bbox_tolerance_mm, expected_volume_mm3, volume_tolerance_pct, expected_holes_count, require_watertight_manifold})"}}},
                {"compare_previous", {{"type", "boolean"}, {"default", false}, {"description", "Compute 3D boolean volumetric_diff against the previous CAD snapshot"}}}
            },
            {}
        },
        {
            "freecad_render_view",
            "freecad",
            "Render multi-angle 4-view orthographic/isometric (top, front, right, iso) PNG snapshots for visual AI shape verification.",
            {
                {"document_path", {{"type", "string"}, {"description", "Optional path to .FCStd document"}}},
                {"output_dir", {{"type", "string"}, {"description", "Directory to write rendered PNG images"}}},
                {"views", {{"type", "array"}, {"description", "View angles to render (e.g. ['top', 'front', 'right', 'iso'])"}}},
                {"preset", {{"type", "string"}, {"description", "Optional view matrix preset: 'quad' renders ['top', 'front', 'right', 'iso'] and verifies view_matrix_complete"}}},
                {"four_view", {{"type", "boolean"}, {"default", false}, {"description", "Render standard 4-view orthographic+isometric inspection matrix"}}}
            },
            {}
        },
        {
            "freecad_export_print_files",
            "freecad",
            "Export slicer-ready .stl, .3mf, .step, and robot URDF mass/CoM/inertia metadata.",
            {
                {"document_path", {{"type", "string"}, {"description", "Source .FCStd document path"}}},
                {"output_dir", {{"type", "string"}, {"description", "Target export directory"}}},
                {"formats", {{"type", "array"}, {"description", "Export formats (['stl', '3mf', 'step', 'urdf'])"}}}
            },
            {"output_dir"}
        },
        {
            "freecad_invoke_api",
            "freecad",
            "Invoke whitelisted FreeCAD workbench/module operations (FreeCAD, Part, PartDesign, Sketcher, Mesh, Spreadsheet, TechDraw, Import).",
            {
                {"module", {{"type", "string"}, {"description", "Whitelisted FreeCAD module name"}}},
                {"method", {{"type", "string"}, {"description", "Method name within the module"}}},
                {"args", {{"type", "array"}, {"description", "Positional arguments for the method"}}}
            },
            {"module", "method"}
        },
        // 26..36: EasyEDA Pro Tools (frog) + EasyEDA Converter
        {
            "easyeda_live_status",
            "easyeda",
            "Check live EasyEDA Pro desktop extension attachment on AppPluginRelay (:3893), active project/document, and 25-call recent_calls telemetry ring buffer.",
            nlohmann::json::object(),
            {}
        },
        {
            "easyeda_search_library",
            "easyeda",
            "Search LCSC / EasyEDA component catalog (Cxxxxxx part numbers, JLCPCB Basic/Extended tier, live stock).",
            {
                {"query", {{"type", "string"}, {"description", "Component or LCSC C-number search query"}}},
                {"prefer_basic", {{"type", "boolean"}, {"description", "Prefer JLCPCB Basic library parts"}}}
            },
            {"query"}
        },
        {
            "easyeda_inspect_schematic",
            "easyeda",
            "Read live schematic components, wires, pins, and automatic erc_audit from EasyEDA Pro with optional reference/net/summary filtering.",
            {
                {"schematic_path", {{"type", "string"}, {"description", "Optional schematic file path fallback"}}},
                {"references", {{"type", "array"}, {"description", "Optional list of component designators to filter (e.g. ['XT1', 'R16']); aliases: refs, component_refs"}}},
                {"nets", {{"type", "array"}, {"description", "Optional list of net names to filter components and wires (e.g. ['SDA', 'GND'])"}}},
                {"net_filter", {{"type", "string"}, {"description", "Optional single net name filter (alias for nets: [net])"}}},
                {"component_types", {{"type", "array"}, {"description", "Optional component types to include (e.g. ['part', 'netflag'])"}}},
                {"include_pins", {{"type", "boolean"}, {"default", true}, {"description", "Include component pin arrays (default: true)"}}},
                {"include_wires", {{"type", "boolean"}, {"default", true}, {"description", "Include wire segments array (default: true)"}}},
                {"summary_only", {{"type", "boolean"}, {"default", false}, {"description", "Return counts and erc_audit only without raw component/wire arrays (default: false)"}}}
            },
            {}
        },
        {
            "easyeda_edit_schematic",
            "easyeda",
            "Place/modify components (with optional near_reference/auto_place 50-mil grid collision-free placement and preserve_connections wire rubber-banding), auto-annotate designators (annotate_schematic), wire pins to nets via outward stubs (connect_to_net), modify pin no_connected state, add netflags, draw orthogonal wires, and delete primitives in live EasyEDA Pro schematic (defaults to 'mil' canvas units).",
            {
                {"units", {{"type", "string"}, {"default", "mil"}, {"description", "Coordinate units: 'mil' (default, 1:1 EasyEDA canvas units) or 'mm'"}}},
                {"preserve_connections", {{"type", "boolean"}, {"default", false}, {"description", "Stretch attached schematic wires when moving components in modify_components (default: false)"}}},
                {"operations", {{"type", "array"}, {"description", "Schematic primitive operations"}}},
                {"symbols", {{"type", "array"}, {"description", "Component placements"}}},
                {"add_components", {{"type", "array"}, {"description", "Declarative component placements ({reference, lcsc, uuid, library_uuid, value, unique_id, x, y, near_reference, auto_place, rotation, mirror})"}}},
                {"annotate_schematic", {{"type", "boolean"}, {"description", "Deterministically assign sequential designators (R1..Rn, C1..Cn, U1..Un) to unannotated or duplicate components and verify readback"}}},
                {"connect_to_net", {{"type", "array"}, {"description", "Outward 50-mil grid wire stub + net label/netflag router ({reference, pin_number, net, stub_length_mils, use_netflag})"}}},
                {"modify_components", {{"type", "array"}, {"description", "Modify existing schematic components ({id, reference, value, unique_id, footprint, x, y, rotation, preserve_connections})"}}},
                {"modify_pins", {{"type", "array"}, {"description", "Modify schematic pins ({pin_id, no_connected})"}}},
                {"modify_wires", {{"type", "array"}, {"description", "Modify schematic wires ({id, net, line})"}}},
                {"add_netflags", {{"type", "array"}, {"description", "Add power/ground netflags ({net, type, x, y, rotation})"}}},
                {"wires", {{"type", "array"}, {"description", "Wire segments"}}},
                {"add_wires", {{"type", "array"}, {"description", "Declarative wire segments ({points, x1, y1, x2, y2, net})"}}},
                {"connect_pins", {{"type", "array"}, {"description", "Auto-wire pin pairs ({from, to, net})"}}},
                {"delete_primitives", {{"type", "array"}, {"description", "Primitive IDs to delete from schematic"}}},
                {"delete_ids", {{"type", "array"}, {"description", "Primitive IDs to delete from schematic (alias for delete_primitives)"}}}
            },
            {}
        },
        {
            "easyeda_sync_sch_to_pcb",
            "easyeda",
            "Synchronize schematic changes, footprints, and netlist into the EasyEDA Pro PCB document (or preview diff with dry_run: true).",
            {
                {"dry_run", {{"type", "boolean"}, {"default", false}, {"description", "Preview pre-sync netlist/footprint diff without mutating the PCB (default: false)"}}},
                {"trigger_native_import", {{"type", "boolean"}, {"default", false}, {"description", "Trigger native EasyEDA Pro Import Changes via Windows UI Automation on Windows (default: false)"}}},
                {"resolve_value_templates", {{"type", "boolean"}, {"default", false}, {"description", "Resolve ={Value} and ={Manufacturer Part} parameter templates to real values on the PCB (default: false)"}}},
                {"reconcile_net_names", {{"type", "boolean"}, {"default", false}, {"description", "Reconcile unnamed schematic wire nets with matching PCB pad nets (default: false)"}}},
                {"sync_unique_ids", {{"type", "boolean"}, {"default", false}, {"description", "Align uniqueId between schematic and PCB components by reference (default: false)"}}},
                {"fix_subcircuit_blocks", {{"type", "boolean"}, {"default", false}, {"description", "Demote broken subcircuit blocks causing netlist fatalError to annotations (default: false)"}}},
                {"push_synthesized_netlist", {{"type", "boolean"}, {"default", false}, {"description", "Push synthesized schematic pin net assignments directly to PCB pads and tracks (default: false)"}}}
            },
            {}
        },
        {
            "easyeda_inspect_pcb",
            "easyeda",
            "Inspect EasyEDA Pro PCB board outline, component placements, pads, tracks, vias, copper pours, and full-board connectivity_audit with optional reference/net/summary filtering.",
            {
                {"references", {{"type", "array"}, {"description", "Optional list of component designators to filter (e.g. ['C35', 'U1']); aliases: refs, component_refs"}}},
                {"nets", {{"type", "array"}, {"description", "Optional list of net names to filter pads, tracks, vias, and pours (e.g. ['GND', '+5V'])"}}},
                {"net_filter", {{"type", "string"}, {"description", "Optional single net name filter (alias for nets: [net])"}}},
                {"layers", {{"type", "array"}, {"description", "Optional list of layers to filter pads, tracks, and pours (e.g. ['TopLayer', 'BottomLayer', 'InnerLayer1'])"}}},
                {"bbox", {{"type", "object"}, {"description", "Optional spatial bounding box filter {x1, y1, x2, y2} in canvas units"}}},
                {"include_raw_primitives", {{"type", "boolean"}, {"default", false}, {"description", "Include full unfiltered pads, tracks, vias, and pours arrays (default: false)"}}},
                {"summary_only", {{"type", "boolean"}, {"default", false}, {"description", "Return counts and connectivity_audit only without primitive arrays (default: false)"}}},
                {"include_audit_details", {{"type", "boolean"}, {"default", false}, {"description", "With summary_only: true, retain full unassigned_pads and decoupling_distance_warnings arrays (default: false, payloads < 2KB)"}}}
            },
            {}
        },
        {
            "easyeda_edit_pcb",
            "easyeda",
            "Draw board outline, place/move/rotate/flip footprints (with optional preserve_connections track rubber-banding), update pad nets, delete primitives, add copper pours, and route tracks/vias in EasyEDA Pro (defaults to 'mil' canvas units).",
            {
                {"units", {{"type", "string"}, {"default", "mil"}, {"description", "Coordinate units: 'mil' (default, 1:1 EasyEDA canvas units) or 'mm'"}}},
                {"preserve_connections", {{"type", "boolean"}, {"default", false}, {"description", "Stretch attached PCB tracks when moving footprints in move_components/placements (default: false)"}}},
                {"outline", {{"type", "object"}, {"description", "Board outline dimensions"}}},
                {"placements", {{"type", "array"}, {"description", "Component placement updates"}}},
                {"move_components", {{"type", "array"}, {"description", "Move/rotate/flip existing PCB footprints ({id, reference, x, y, rotation, layer, preserve_connections})"}}},
                {"place_components", {{"type", "array"}, {"description", "Instantiate new PCB footprints ({reference, lcsc, uuid, library_uuid, x, y, rotation, layer})"}}},
                {"modify_pads", {{"type", "array"}, {"description", "Update pad net assignments ({id, net})"}}},
                {"modify_tracks", {{"type", "array"}, {"description", "Modify width, layer, or net of existing PCB tracks ({id, track_id, primitive_id, net, layer, width, width_mm, to_width, to_width_mm})"}}},
                {"modify_components", {{"type", "array"}, {"description", "Update component properties ({id, reference, value, designator, footprint})"}}},
                {"resolve_value_templates", {{"type", "boolean"}, {"default", false}, {"description", "Resolve ={Value} and ={Manufacturer Part} parameter templates on components to concrete values"}}},
                {"rebuild_pours", {{"type", "boolean"}, {"default", false}, {"description", "Rebuild/re-pour all copper pours on the active PCB after edits"}}},
                {"delete_primitives", {{"type", "array"}, {"description", "Delete PCB tracks, copper lines, vias, or components ({id, type} or primitive ID string)"}}},
                {"delete_ids", {{"type", "array"}, {"description", "Delete PCB tracks, copper lines, vias, or components (alias for delete_primitives)"}}},
                {"tracks", {{"type", "array"}, {"description", "PCB trace segments or polyline points/line ({net, layer, x1, y1, x2, y2, width, points, line})"}}},
                {"add_tracks", {{"type", "array"}, {"description", "Declarative PCB trace segments ({net, layer, x1, y1, x2, y2, width})"}}},
                {"vias", {{"type", "array"}, {"description", "PCB vias"}}},
                {"add_vias", {{"type", "array"}, {"description", "Declarative PCB vias ({net, x, y, drill, size})"}}},
                {"zones", {{"type", "array"}, {"description", "Copper pour regions"}}},
                {"autoroute", {{"type", "boolean"}, {"default", false}, {"description", "After applying the other edits, route all nets the connectivity audit reports open and commit tracks/vias (accepts the eda_calc_pcb_autoroute live-mode keys: engine, native_first, nets, respect_board_outline, allow_drc_violations, pcb_uuid, rule keys)"}}},
                {"engine", {{"type", "string"}, {"default", "auto"}, {"description", "Autoroute engine: auto, easyeda_native, or cpp_steiner"}}},
                {"native_first", {{"type", "boolean"}, {"default", false}, {"description", "With autoroute and engine=auto, run the EasyEDA Pro native auto-router before the C++ router"}}},
                {"allow_drc_violations", {{"type", "boolean"}, {"default", false}, {"description", "Commit autoroute output even when the router reports DRC violations"}}}
            },
            {}
        },
        {
            "easyeda_run_drc",
            "easyeda",
            "Run live Schematic ERC (with geometric/topological erc_audit) or PCB DRC (with 3D connectivity_audit) inside EasyEDA Pro and return structured violations.",
            {
                {"target", {{"type", "string"}, {"default", "pcb"}, {"description", "Check target: pcb (default) or schematic"}}},
                {"summary_only", {{"type", "boolean"}, {"default", false}, {"description", "Return violation summary and counts only without detailed violations array"}}},
                {"net_filter", {{"type", "string"}, {"description", "Filter violations by net name"}}},
                {"error_types", {{"type", "array"}, {"description", "Filter violations by error type categories"}}},
                {"include_verbose_error", {{"type", "boolean"}, {"default", false}, {"description", "Include verbose error diagnostics from EasyEDA Pro DRC"}}},
                {"include_audit_details", {{"type", "boolean"}, {"default", false}, {"description", "With summary_only: true, retain full unassigned_pads and decoupling_distance_warnings in connectivity_audit"}}}
            },
            {}
        },
        {
            "easyeda_export_jlcpcb",
            "easyeda",
            "Export turnkey JLCPCB Gerber ZIP, BOM CSV, Pick-and-Place CPL CSV, and Specctra .dsn into the workspace directory.",
            {
                {"output_dir", {{"type", "string"}, {"description", "Sandboxed output directory for JLCPCB manufacturing files"}}}
            },
            {"output_dir"}
        },
        {
            "easyeda_invoke_api",
            "easyeda",
            "Invoke whitelisted eda.<module>.<method> API calls inside EasyEDA Pro or introspect @jlceda/pro-api-types signatures offline via describe_api / search_api.",
            {
                {"api_path", {{"type", "string"}, {"description", "Whitelisted API path (e.g. eda.sch_PrimitiveComponent.getAll)"}}},
                {"args", {{"type", "array"}, {"description", "Arguments array"}}},
                {"describe_api", {{"type", "string"}, {"description", "Offline @jlceda/pro-api-types API signature lookup by path (e.g. 'eda.pcb_PrimitiveVia.create')"}}},
                {"search_api", {{"type", "string"}, {"description", "Offline @jlceda/pro-api-types API keyword search (e.g. 'PrimitiveLine')"}}},
                {"inspect_module", {{"type", "boolean"}, {"default", false}, {"description", "Inspect available methods on a 2-part module path without calling a method (e.g. eda.pcb_PrimitivePour)"}}}
            },
            {}
        },
        {
            "easyeda_convert",
            "easyeda",
            "Convert EasyEDA JSON schematic/PCB files on disk into KiCad 8 .kicad_sch/.kicad_pcb S-expressions on a 50-mil grid.",
            {
                {"input_path", {{"type", "string"}, {"description", "Source EasyEDA JSON file path"}}},
                {"output_path", {{"type", "string"}, {"description", "Target KiCad 8 .kicad_sch or .kicad_pcb file path"}}}
            },
            {"input_path", "output_path"}
        }
    };
}

} // anonymous namespace

McpServer::McpServer(StateStore& stateStore,
                     DynamicToolRegistry* dynamicRegistry,
                     TcpGateway* tcpGateway)
    : _stateStore(stateStore),
      _dynamicRegistry(dynamicRegistry),
      _tcpGateway(tcpGateway),
      _defaultProfile("all") {
}

void McpServer::notifyToolsListChanged() {
    if (_notificationBroadcaster) {
        nlohmann::json notif = {
            {"jsonrpc", "2.0"},
            {"method", "notifications/tools/list_changed"},
            {"params", nlohmann::json::object()}
        };
        _notificationBroadcaster(notif.dump());
    }
}

bool McpServer::isEdaTool(const std::string& toolName) {
    if (EdaAccelerators::isAcceleratorTool(toolName)) {
        return true;
    }
    return (toolName.rfind("kicad_", 0) == 0 ||
            toolName.rfind("freecad_", 0) == 0 ||
            toolName.rfind("easyeda_", 0) == 0);
}

bool McpServer::isEdaToolEnabledInConfig(const std::string& toolName) const {
    EdaBridgeConfig cfg = _edaBridge ? _edaBridge->getConfig() : EdaBridgeConfig();
    if (EdaAccelerators::isAcceleratorTool(toolName)) {
        return cfg.accelerators.enabled;
    }
    bool dynRegistered = (_dynamicRegistry != nullptr && _dynamicRegistry->hasTool(toolName));
    if (!cfg.enabled && !dynRegistered) {
        return false;
    }
    if (toolName.rfind("kicad_", 0) == 0) {
        return cfg.kicad.enabled;
    }
    if (toolName.rfind("freecad_", 0) == 0) {
        return cfg.freecad.enabled;
    }
    if (toolName.rfind("easyeda_", 0) == 0) {
        return cfg.easyeda.enabled;
    }
    return false;
}

bool McpServer::isToolAllowedInProfile(const std::string& toolName, const std::string& profile) {
    if (toolName == "eda_bridge_status") {
        return false;
    }

    if (profile.empty() || profile == "all") {
        return true;
    }

    // Core AI quota and usage insights tools are always accessible in all profiles
    if (toolName == "check_antigravity_quota" ||
        toolName == "check_cursor_usage" ||
        toolName == "check_claude_usage" ||
        toolName == "get_combined_ai_status" ||
        toolName == "get_usage_insights" ||
        toolName == "get_usage_report" ||
        toolName == "export_usage_dataset" ||
        toolName == "describe_usage_dataset" ||
        toolName == "compare_experiment") {
        return true;
    }

    if (profile == "core") {
        return false;
    }

    if (profile == "embedded") {
        return (toolName.rfind("embdevenv_", 0) == 0);
    }

    if (profile == "network") {
        return (toolName.rfind("lan_", 0) == 0 ||
                toolName.rfind("firewall_", 0) == 0 ||
                toolName.rfind("snmp_", 0) == 0);
    }

    if (profile == "mesh") {
        return (toolName.rfind("meshmon_", 0) == 0);
    }

    if (profile == "mail") {
        return (toolName.rfind("mail_", 0) == 0);
    }

    if (profile == "eda" || profile == "cad") {
        return isEdaTool(toolName);
    }

    return true;
}

std::string McpServer::detectProfileFromWorkspace(const std::string& ws) {
    if (ws.empty()) {
        return "";
    }

    std::string lower = ws;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);

    if (lower.find("kicad") != std::string::npos ||
        lower.find("freecad") != std::string::npos ||
        lower.find("easyeda") != std::string::npos ||
        lower.find("pcb") != std::string::npos ||
        lower.find("cad") != std::string::npos ||
        lower.find("robot") != std::string::npos ||
        lower.find("hw-") != std::string::npos) {
        return "eda";
    }

    if (lower.find("amba-virt") != std::string::npos ||
        lower.find("robohero") != std::string::npos ||
        lower.find("embdevenv") != std::string::npos) {
        return "embedded";
    }

    if (lower.find("mesh") != std::string::npos) {
        return "mesh";
    }

    if (lower.find("netmon") != std::string::npos) {
        return "network";
    }

    if (lower.find("aimon") != std::string::npos) {
        return "all";
    }

    if (lower.find("intelligence") != std::string::npos) {
        return "core";
    }

    return "";
}

void McpServer::run() {
    std::string line;
    while (std::getline(std::cin, line)) {
        if (line.empty()) continue;

        try {
            nlohmann::json request = nlohmann::json::parse(line, nullptr, false);
            if (request.is_discarded()) {
                std::cerr << "[McpServer] Warning: malformed JSON input: " << line << std::endl;
                continue;
            }

            nlohmann::json response = handleMessage(request);
            if (!response.is_null()) {
                std::cout << response.dump() << "\n";
                std::cout.flush();
            }
        } catch (const std::exception& e) {
            std::cerr << "[McpServer] Exception handling request: " << e.what() << std::endl;
        }
    }
}

nlohmann::json McpServer::handleMessage(const nlohmann::json& request, const std::string& profile, bool isStreamableHttp) {
    if (!request.is_object() || !request.contains("method") || !request["method"].is_string()) {
        if (request.is_object() && request.contains("id") && !request["id"].is_null()) {
            return {
                {"jsonrpc", "2.0"},
                {"id", request["id"]},
                {"error", {
                    {"code", -32600},
                    {"message", "Invalid Request"}
                }}
            };
        }
        return nullptr;
    }

    const bool isNotification = !request.contains("id");
    nlohmann::json id = request.value("id", nlohmann::json());

    std::string method = request["method"].get<std::string>();
    std::string effectiveProfile = !profile.empty() ? profile : this->_defaultProfile;

    if (method == "initialize") {
        if (isNotification) {
            return nullptr;
        }
        return handleInitialize(id, request.value("params", nlohmann::json::object()), isStreamableHttp);
    } else if (method == "notifications/initialized") {
        return nullptr;
    } else if (method.rfind("notifications/", 0) == 0) {
        return nullptr;
    } else if (method == "ping") {
        if (isNotification) {
            return nullptr;
        }
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result", nlohmann::json::object()}
        };
    } else if (method == "tools/list") {
        if (isNotification) {
            return nullptr;
        }
        return handleToolsList(id, effectiveProfile);
    } else if (method == "tools/call") {
        if (isNotification) {
            handleToolsCall(id, request.value("params", nlohmann::json::object()), effectiveProfile);
            return nullptr;
        }
        return handleToolsCall(id, request.value("params", nlohmann::json::object()), effectiveProfile);
    } else if (method == "resources/list") {
        if (isNotification) {
            return nullptr;
        }
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result", {{"resources", nlohmann::json::array()}}}
        };
    } else if (method == "resources/templates/list") {
        if (isNotification) {
            return nullptr;
        }
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result", {{"resourceTemplates", nlohmann::json::array()}}}
        };
    } else if (method == "prompts/list") {
        if (isNotification) {
            return nullptr;
        }
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result", {{"prompts", nlohmann::json::array()}}}
        };
    } else if (method == "logging/setLevel") {
        if (isNotification) {
            return nullptr;
        }
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result", nlohmann::json::object()}
        };
    }

    if (!isNotification && !id.is_null()) {
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"error", {
                {"code", -32601},
                {"message", "Method not found: " + method}
            }}
        };
    }

    return nullptr;
}

nlohmann::json McpServer::handleInitialize(const nlohmann::json& id, const nlohmann::json& params, bool isStreamableHttp) {
    std::string clientVersion = "";
    if (params.is_object() && params.contains("protocolVersion") && params["protocolVersion"].is_string()) {
        clientVersion = params["protocolVersion"].get<std::string>();
    }
    std::string negotiatedVersion;
    if (!clientVersion.empty()) {
        negotiatedVersion = (clientVersion == "2025-03-26") ? "2025-03-26" : "2024-11-05";
    } else {
        negotiatedVersion = isStreamableHttp ? "2025-03-26" : "2024-11-05";
    }

    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result", {
            {"protocolVersion", negotiatedVersion},
            {"capabilities", {
                {"tools", {
                    {"listChanged", true}
                }},
                {"resources", nlohmann::json::object()},
                {"prompts", nlohmann::json::object()}
            }},
            {"serverInfo", {
                {"name", "aimon"},
                {"version", AIMON_VERSION_STRING}
            }}
        }}
    };
}

nlohmann::json McpServer::handleToolsList(const nlohmann::json& id, const std::string& profile) {
    nlohmann::json toolsArray = nlohmann::json::array();

    // 1. Core AI Quota Tools (always included)
    toolsArray.push_back({
        {"name", "check_antigravity_quota"},
        {"description", "Returns Google Antigravity remaining capacity %, prompt credits, flow credits, and model reset timestamps."},
        {"inputSchema", {
            {"type", "object"},
            {"properties", nlohmann::json::object()}
        }}
    });

    toolsArray.push_back({
        {"name", "check_cursor_usage"},
        {"description", "Returns Cursor fast requests used vs limit, plan tier, and billing cycle reset date."},
        {"inputSchema", {
            {"type", "object"},
            {"properties", nlohmann::json::object()}
        }}
    });

    toolsArray.push_back({
        {"name", "check_claude_usage"},
        {"description", "Returns estimated Claude Code usage and cost per account: tokens and est. cost over 5 hours, 7 days, the configured window and the billing cycle, per-model breakdown, plan tier, and price freshness. Figures are estimates at published list prices from local transcripts and can differ from the billing page."},
        {"inputSchema", {
            {"type", "object"},
            {"properties", nlohmann::json::object()}
        }}
    });

    toolsArray.push_back({
        {"name", "get_combined_ai_status"},
        {"description", "Returns a comprehensive markdown summary of Google Antigravity, Cursor and Claude Code usage, quotas and limits."},
        {"inputSchema", {
            {"type", "object"},
            {"properties", nlohmann::json::object()}
        }}
    });

    // 2. Usage Insights & Workflow-Coaching Tools (available in all profiles)
    toolsArray.push_back({
        {"name", "get_usage_insights"},
        {"description", "Returns programmatic AI usage and workflow-coaching findings across Claude Code, Cursor, and Google Antigravity, with severity, confidence, sample size n, and suggested experiments."},
        {"inputSchema", {
            {"type", "object"},
            {"properties", {
                {"platform", {{"type", "string"}, {"description", "Optional platform filter: claude, cursor, or antigravity"}}},
                {"days", {{"type", "integer"}, {"description", "Lookback window in days (default: 30)"}}},
                {"min_severity", {{"type", "string"}, {"description", "Optional minimum severity filter: info, warn, or high"}}}
            }}
        }}
    });

    toolsArray.push_back({
        {"name", "get_usage_report"},
        {"description", "Returns structured AI token, cache-hit ratio, thinking token, and estimated cost breakdowns grouped by project, model, day, tool, or session."},
        {"inputSchema", {
            {"type", "object"},
            {"properties", {
                {"platform", {{"type", "string"}, {"description", "Optional platform filter: claude, cursor, or antigravity"}}},
                {"days", {{"type", "integer"}, {"description", "Lookback window in days (default: 30)"}}},
                {"group_by", {{"type", "string"}, {"description", "Grouping dimension: project (default), model, day, tool, or session"}}}
            }}
        }}
    });

    toolsArray.push_back({
        {"name", "export_usage_dataset"},
        {"description", "Exports the normalized, privacy-preserving AI usage dataset (ins_requests, ins_sessions, ins_daily, ins_tool_calls, ins_quota, ins_spend_daily, ins_generations, ins_prompts, ins_findings) to JSONL, CSV, or self-contained SQLite."},
        {"inputSchema", {
            {"type", "object"},
            {"properties", {
                {"output_dir", {{"type", "string"}, {"description", "Target directory (default: ~/.local/share/aimon/exports)"}}},
                {"format", {{"type", "string"}, {"description", "Export format: jsonl (default), csv, or sqlite"}}},
                {"days", {{"type", "integer"}, {"description", "Lookback window in days (default: 90)"}}},
                {"anonymize_projects", {{"type", "boolean"}, {"description", "Hash project names in exported files (default: false)"}}}
            }}
        }}
    });

    toolsArray.push_back({
        {"name", "describe_usage_dataset"},
        {"description", "Returns schema documentation, privacy guarantees, and sample SQL queries for the normalized insights.db tables."},
        {"inputSchema", {
            {"type", "object"},
            {"properties", nlohmann::json::object()}
        }}
    });

    toolsArray.push_back({
        {"name", "compare_experiment"},
        {"description", "Compares before/after metrics for a workflow-coaching detector around a split timestamp and returns an improved/regressed/unchanged/insufficient_data verdict."},
        {"inputSchema", {
            {"type", "object"},
            {"properties", {
                {"detector", {{"type", "string"}, {"description", "Detector identifier (e.g. cache_hit_collapse, subagent_fanout_overhead, short_vague_prompt_tax)"}}},
                {"platform", {{"type", "string"}, {"description", "Optional platform filter: claude, cursor, or antigravity"}}},
                {"split_epoch", {{"type", "integer"}, {"description", "Unix timestamp dividing before and after windows (default: 7 days ago)"}}}
            }},
            {"required", nlohmann::json::array({"detector"})}
        }}
    });

    // 3. EDA/CAD & Local CPU Accelerator Tools (36 tools, filtered by profile & component config)
    for (const auto& desc : getEdaToolDescriptors()) {
        std::string tName(desc.name);
        if (!isToolAllowedInProfile(tName, profile)) {
            continue;
        }
        if (!isEdaToolEnabledInConfig(tName)) {
            continue;
        }
        nlohmann::json schema = {
            {"type", "object"},
            {"properties", desc.properties}
        };
        if (!desc.required.empty()) {
            schema["required"] = desc.required;
        }
        toolsArray.push_back({
            {"name", tName},
            {"description", desc.description},
            {"inputSchema", schema}
        });
    }

    // 4. Dynamic Satellite Tools filtered by active profile (excluding EDA tools handled above)
    if (profile != "core" && _dynamicRegistry) {
        nlohmann::json dynTools = _dynamicRegistry->getToolsListJson();
        if (dynTools.is_array()) {
            for (const auto& dt : dynTools) {
                if (dt.contains("name") && dt["name"].is_string()) {
                    std::string tName = dt["name"].get<std::string>();
                    if (isEdaTool(tName) || tName == "eda_bridge_status") {
                        continue;
                    }
                    if (isToolAllowedInProfile(tName, profile)) {
                        toolsArray.push_back(dt);
                    }
                }
            }
        }
    }

    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result", {
            {"tools", toolsArray}
        }}
    };
}

nlohmann::json McpServer::handleToolsCall(const nlohmann::json& id, const nlohmann::json& params, const std::string& profile) {
    std::string toolName = params.value("name", "");

    if (!isToolAllowedInProfile(toolName, profile)) {
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"error", {
                {"code", -32601},
                {"message", "Tool '" + toolName + "' is not available under active profile '" + profile + "'"}
            }}
        };
    }

    if (isEdaTool(toolName)) {
        if (!isEdaToolEnabledInConfig(toolName)) {
            return {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"error", {
                    {"code", -32601},
                    {"message", "Tool '" + toolName + "' is disabled in EdaBridgeConfig"}
                }}
            };
        }

        nlohmann::json args = params.value("arguments", nlohmann::json::object());
        nlohmann::json edaRes;
        bool useDynGateway = (!EdaAccelerators::isAcceleratorTool(toolName) &&
                              (!_edaBridge || !_edaBridge->getConfig().enabled) &&
                              _tcpGateway != nullptr &&
                              _dynamicRegistry != nullptr &&
                              _dynamicRegistry->hasTool(toolName));
        if (useDynGateway) {
            nlohmann::json gwArgs = args;
            if (_edaBridge && !_edaBridge->getConfig().authSecret.empty() &&
                gwArgs.is_object() && !gwArgs.contains("_auth_token")) {
                gwArgs["_auth_token"] = _edaBridge->getConfig().authSecret;
            }
            std::string gwErr;
            if (!_tcpGateway->callTool(toolName, gwArgs, edaRes, gwErr, 45000)) {
                edaRes = {{"ok", false}, {"error", gwErr}};
            }
        } else if (_edaBridge) {
            edaRes = _edaBridge->callTool(toolName, args);
        } else {
            EdaBridge fallbackBridge;
            edaRes = fallbackBridge.callTool(toolName, args);
        }

        bool isErr = edaRes.is_object() && !edaRes.value("ok", true);
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"result", {
                {"isError", isErr},
                {"content", {
                    {
                        {"type", "text"},
                        {"text", edaRes.dump(2)}
                    }
                }}
            }}
        };
    }

    AggregateStatus current = _stateStore.getStatus();
    if (!current.antigravity.isRunning && _onRecoverAntigravity &&
        (toolName == "check_antigravity_quota" || toolName == "get_combined_ai_status")) {
        try {
            _onRecoverAntigravity();
            current = _stateStore.getStatus();
        } catch (...) {
        }
    }
    std::string contentText;

    if (toolName == "check_antigravity_quota") {
        contentText = formatAntigravityStatus(current.antigravity);
    } else if (toolName == "check_cursor_usage") {
        contentText = formatCursorStatus(current.cursor);
    } else if (toolName == "check_claude_usage") {
        contentText = formatClaudeStatus(current.claude);
    } else if (toolName == "get_combined_ai_status") {
        contentText = formatCombinedStatus(current);
    } else if (toolName == "describe_usage_dataset") {
        contentText = InsightEngine::describeDataset().dump(2);
    } else if (toolName == "get_usage_insights") {
        if (!_insightEngine) {
            contentText = nlohmann::json({{"error", "InsightEngine is not enabled"}, {"findings", nlohmann::json::array()}}).dump(2);
        } else {
            nlohmann::json args = params.value("arguments", nlohmann::json::object());
            std::string plat = args.value("platform", "");
            int days = args.value("days", 30);
            std::string minSev = args.value("min_severity", "");
            contentText = _insightEngine->getInsights(plat, days, minSev).dump(2);
        }
    } else if (toolName == "get_usage_report") {
        if (!_insightEngine) {
            contentText = nlohmann::json({{"error", "InsightEngine is not enabled"}, {"rows", nlohmann::json::array()}}).dump(2);
        } else {
            nlohmann::json args = params.value("arguments", nlohmann::json::object());
            std::string plat = args.value("platform", "");
            int days = args.value("days", 30);
            std::string groupBy = args.value("group_by", "project");
            contentText = _insightEngine->getUsageReport(plat, days, groupBy).dump(2);
        }
    } else if (toolName == "export_usage_dataset") {
        if (!_insightEngine) {
            contentText = nlohmann::json({{"error", "InsightEngine is not enabled"}, {"files", nlohmann::json::array()}}).dump(2);
        } else {
            nlohmann::json args = params.value("arguments", nlohmann::json::object());
            std::string outDir = args.value("output_dir", "");
            std::string fmt = args.value("format", "jsonl");
            int days = args.value("days", 90);
            bool anon = args.value("anonymize_projects", false);
            contentText = _insightEngine->exportDataset(outDir, fmt, days, anon).dump(2);
        }
    } else if (toolName == "compare_experiment") {
        nlohmann::json args = params.value("arguments", nlohmann::json::object());
        std::string det = args.value("detector", "");
        if (det.empty()) {
            return {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"error", {{"code", -32602}, {"message", "Missing required argument 'detector'"}}}
            };
        }
        if (!_insightEngine) {
            contentText = nlohmann::json({{"detector", det}, {"verdict", "insufficient_data"}}).dump(2);
        } else {
            std::string plat = args.value("platform", "");
            int64_t splitEpoch = args.value("split_epoch", int64_t(0));
            contentText = _insightEngine->compareExperiment(det, plat, splitEpoch).dump(2);
        }
    } else if (_dynamicRegistry && _tcpGateway && _dynamicRegistry->hasTool(toolName)) {
        nlohmann::json args = params.value("arguments", nlohmann::json::object());
        nlohmann::json gwResult;
        std::string gwError;

        int timeoutMs = TcpGateway::calculateToolTimeoutMs(toolName, args);

        bool ok = _tcpGateway->callTool(toolName, args, gwResult, gwError, timeoutMs);
        if (!ok) {
            return {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"error", {
                    {"code", -32603},
                    {"message", "Subsystem tool call failed: " + gwError}
                }}
            };
        }
        if (gwResult.contains("content")) {
            return {
                {"jsonrpc", "2.0"},
                {"id", id},
                {"result", gwResult}
            };
        }
        contentText = gwResult.is_string() ? gwResult.get<std::string>() : gwResult.dump(2);
    } else {
        return {
            {"jsonrpc", "2.0"},
            {"id", id},
            {"error", {
                {"code", -32602},
                {"message", "Unknown tool: " + toolName}
            }}
        };
    }

    return {
        {"jsonrpc", "2.0"},
        {"id", id},
        {"result", {
            {"content", {
                {
                    {"type", "text"},
                    {"text", contentText}
                }
            }}
        }}
    };
}

std::string McpServer::formatAntigravityStatus(const AntigravityStatus& ag) {
    std::ostringstream ss;
    ss << "### Google Antigravity Quota Status\n\n";

    if (!ag.isRunning) {
        ss << "**Status**: Offline\n";
        if (!ag.errorMessage.empty()) {
            ss << "**Note**: " << ag.errorMessage << "\n";
        }
        return ss.str();
    }

    ss << "- **Plan Tier**: " << ag.planTier << "\n";

    if (!ag.availableCredits.empty()) {
        for (const auto& uc : ag.availableCredits) {
            std::string typeDisplay = uc.creditType;
            if (typeDisplay == "GOOGLE_ONE_AI") {
                typeDisplay = "Google One AI credits";
            }
            ss << "- **Available Credits**: **" << uc.creditAmount << "** " << typeDisplay;
            if (uc.minimumCreditAmountForUsage > 0) {
                ss << " (minimum " << uc.minimumCreditAmountForUsage << " per request)";
            }
            ss << "\n";
        }
    }

    if (ag.availablePromptCredits > 0 || ag.availableFlowCredits > 0 ||
        ag.monthlyPromptCredits > 0 || ag.monthlyFlowCredits > 0) {
        ss << "- **Prompt / Flow Credits**: " << ag.availablePromptCredits << " prompt / "
           << ag.availableFlowCredits << " flow available";
        if (ag.monthlyPromptCredits > 0 || ag.monthlyFlowCredits > 0) {
            ss << " (Monthly allocation: " << ag.monthlyPromptCredits << " / "
               << ag.monthlyFlowCredits << ")";
        }
        ss << "\n";
    }
    ss << "\n";

    if (!ag.quotaGroups.empty()) {
        for (const auto& g : ag.quotaGroups) {
            ss << "#### " << g.displayName << "\n";
            if (!g.description.empty()) {
                ss << "*" << g.description << "*\n\n";
            }
            ss << "| Limit Window | Remaining | Reset Time |\n";
            ss << "| :--- | :--- | :--- |\n";
            for (const auto& b : g.buckets) {
                int pct = static_cast<int>(b.remainingFraction * 100.0 + 0.5);
                ss << "| " << b.displayName << " | **" << pct << "%** | "
                   << (b.resetTimeIso.empty() ? "N/A" : b.resetTimeIso) << " |\n";
            }
            ss << "\n";
        }
    } else if (!ag.models.empty()) {
        ss << "| Model | Remaining Capacity | Reset Time |\n";
        ss << "| :--- | :--- | :--- |\n";
        for (const auto& m : ag.models) {
            int pct = static_cast<int>(m.remainingFraction * 100.0 + 0.5);
            ss << "| " << m.modelName << " | " << pct << "% | " << (m.resetTimeIso.empty() ? "N/A" : m.resetTimeIso) << " |\n";
        }
    }

    return ss.str();
}

std::string McpServer::formatCursorStatus(const CursorStatus& cr) {
    std::ostringstream ss;
    ss << "### Cursor Usage & Quota Status\n\n";

    if (!cr.isAuthenticated) {
        ss << "**Status**: Unauthenticated / Free\n";
        if (!cr.planTier.empty()) {
            ss << "- **Tier**: " << cr.planTier << "\n";
        }
        if (!cr.errorMessage.empty()) {
            ss << "- **Note**: " << cr.errorMessage << "\n";
        }
        return ss.str();
    }

    ss << "- **Plan Tier**: " << cr.planTier << "\n";
    ss << "- **Fast Requests Used**: " << cr.fastRequestsUsed;
    if (cr.fastRequestsLimit > 0) {
        ss << " / " << cr.fastRequestsLimit;
        int remaining = cr.fastRequestsLimit - cr.fastRequestsUsed;
        ss << " (" << remaining << " remaining)";
    }
    ss << "\n";
    if (cr.totalSpendUsd > 0.0) {
        ss << "- **Current Billing Cycle Spend**: $" << std::fixed << std::setprecision(2) << cr.totalSpendUsd;
        if (cr.prevCycleSpendUsd > 0.0) {
            ss << " (vs $" << std::fixed << std::setprecision(2) << cr.prevCycleSpendUsd << " previous cycle)";
        }
        ss << "\n";
    }
    if (!cr.cycleResetIso.empty()) {
        ss << "- **Billing Cycle Reset**: " << cr.cycleResetIso << "\n";
    }

    if (!cr.categorySpendList.empty()) {
        ss << "\n**Personal Usage by Model**:\n";
        for (const auto& cat : cr.categorySpendList) {
            if (cat.spendUsd <= 0.0) continue;
            ss << "  - `" << cat.category << "`: $" << std::fixed << std::setprecision(2)
               << cat.spendUsd << " (" << std::fixed << std::setprecision(1) << cat.percentage << "%)\n";
        }
    }

    return ss.str();
}

std::string McpServer::formatCombinedStatus(const AggregateStatus& status) {
    std::ostringstream ss;
    ss << "# AI Subscription & Quota Summary\n\n";
    ss << formatAntigravityStatus(status.antigravity);
    ss << "\n---\n\n";
    ss << formatCursorStatus(status.cursor);
    ss << "\n---\n\n";
    ss << formatClaudeStatus(status.claude);
    return ss.str();
}

namespace {

// Dollars from integer nano-dollars, rounded half up to the cent.
std::string claudeUsd(int64_t nano) {
    if (nano < 0) {
        nano = 0;
    }
    const int64_t cents = (nano + 5000000) / 10000000;
    char buf[48];
    std::snprintf(buf, sizeof(buf), "$%lld.%02lld", static_cast<long long>(cents / 100),
                  static_cast<long long>(cents % 100));
    return buf;
}

std::string claudeTokens(int64_t n) {
    char buf[48];
    if (n < 1000) {
        std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(n));
    } else if (n < 1000000) {
        std::snprintf(buf, sizeof(buf), "%.1fK", static_cast<double>(n) / 1e3);
    } else if (n < 1000000000) {
        std::snprintf(buf, sizeof(buf), "%.2fM", static_cast<double>(n) / 1e6);
    } else {
        std::snprintf(buf, sizeof(buf), "%.2fB", static_cast<double>(n) / 1e9);
    }
    return buf;
}

// Names come from files and config; keep them from breaking markdown tables.
std::string claudeMdSafe(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '|' || c == '`' || c == '\n' || c == '\r') {
            out.push_back('_');
        } else {
            out.push_back(c);
        }
        if (out.size() >= 80) {
            break;
        }
    }
    return out;
}

std::string claudeUtc(int64_t epoch) {
    time_t t = static_cast<time_t>(epoch);
    struct tm tmv;
    gmtime_r(&t, &tmv);
    char buf[48];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M UTC", &tmv);
    return buf;
}

} // namespace

std::string McpServer::formatClaudeStatus(const ClaudeStatus& cl) {
    std::ostringstream ss;
    ss << "### Claude Code Usage (estimated)\n\n";
    if (!cl.enabled) {
        ss << "Claude usage collection is disabled.\n";
        return ss.str();
    }
    if (cl.accounts.empty()) {
        ss << "No Claude accounts are configured.\n";
        return ss.str();
    }
    ss << "_Estimates from Claude Code transcripts on this host at published list prices. "
       << "All dollar figures are est. values, not invoices, and can differ from the billing page "
       << "(price changes, other machines, other products)._\n";

    for (const ClaudeAccountStatus& a : cl.accounts) {
        const char* tierName = a.tier == ClaudeTier::Enterprise ? "Enterprise"
                             : a.tier == ClaudeTier::Personal ? "Personal" : "Unknown tier";
        const char* valueLabel = a.tier == ClaudeTier::Enterprise ? "Est. cost"
                               : a.tier == ClaudeTier::Personal ? "Est. API-equivalent value" : "Est. value";
        ss << "\n#### Account `" << claudeMdSafe(a.name) << "` \xE2\x80\x94 " << tierName;
        if (!a.rawSubscriptionType.empty()) {
            ss << " (" << claudeMdSafe(a.rawSubscriptionType);
            if (!a.rawRateLimitTier.empty()) {
                ss << " / " << claudeMdSafe(a.rawRateLimitTier);
            }
            ss << ")";
        }
        ss << "\n";

        if (!a.hasData) {
            ss << "- **Status**: no Claude Code usage found\n";
        } else {
            if (a.cycleConfigured) {
                ss << "- **" << valueLabel << " this cycle**: " << claudeUsd(a.cycle.costNano);
                if (a.spendLimitUsd > 0.0) {
                    ss << " of $" << std::fixed << std::setprecision(2) << a.spendLimitUsd << " ("
                       << std::setprecision(1) << a.estPctOfLimit << "%)";
                }
                ss << ", cycle resets " << a.cycleResetIso << "\n";
            }
            ss << "- **" << valueLabel << "**: " << claudeUsd(a.last5h.costNano) << " (5 h) \xC2\xB7 "
               << claudeUsd(a.last7d.costNano) << " (7 d) \xC2\xB7 " << claudeUsd(a.window.costNano)
               << " (" << a.windowDays << " d)\n";
            ss << "- **Tokens**: " << claudeTokens(a.last5h.totalTokens()) << " (5 h) \xC2\xB7 "
               << claudeTokens(a.last7d.totalTokens()) << " (7 d) \xC2\xB7 "
               << claudeTokens(a.window.totalTokens()) << " (" << a.windowDays << " d)\n";
            ss << "- **Messages (" << a.windowDays << " d)**: " << a.window.messages << "\n";

            if (!a.models.empty()) {
                ss << "\n| Model | Messages | Tokens | Est. cost |\n|---|---:|---:|---:|\n";
                size_t shown = 0;
                for (const ClaudeModelUsage& m : a.models) {
                    if (++shown > 10) {
                        break;
                    }
                    const int64_t tokens = m.input + m.output + m.cacheRead + m.cacheWrite5m + m.cacheWrite1h;
                    ss << "| `" << claudeMdSafe(m.model) << "` | " << m.messages << " | " << claudeTokens(tokens)
                       << " | " << claudeUsd(m.costNano) << " |\n";
                }
                ss << "\n";
            }
            if (!a.unpricedModels.empty()) {
                ss << "- **Unpriced models**: ";
                for (size_t i = 0; i < a.unpricedModels.size(); ++i) {
                    ss << (i ? ", " : "") << "`" << claudeMdSafe(a.unpricedModels[i]) << "`";
                }
                ss << " (tokens counted, no cost)\n";
            }
        }
        if (a.skippedLines > 0) {
            ss << "- **Skipped**: " << a.skippedLines << " lines skipped (malformed or out of range)\n";
        }
        if (!a.errorMessage.empty()) {
            ss << "- **Error**: " << claudeMdSafe(a.errorMessage) << "\n";
        }
        if (!a.warning.empty()) {
            ss << "- **Warning**: " << claudeMdSafe(a.warning) << "\n";
        }
    }

    ss << "\n- **Prices**: ";
    if (cl.pricing.fetchedAtEpoch > 0) {
        ss << cl.pricing.modelsLoaded << " models, as of " << claudeUtc(cl.pricing.fetchedAtEpoch);
        if (cl.pricing.stale) {
            ss << " \xE2\x80\x94 STALE (no successful fetch for over 3 refresh intervals)";
        }
        if (cl.pricing.quarantinedCount > 0) {
            ss << "; " << cl.pricing.quarantinedCount << " models quarantined (left unpriced)";
        }
    } else {
        ss << "none loaded";
    }
    ss << "\n";
    if (!cl.pricing.error.empty()) {
        ss << "- **Price fetch**: " << claudeMdSafe(cl.pricing.error) << "\n";
    }
    return ss.str();
}

} // namespace aimon

/*
 * Local variables:
 * mode: C++
 * c-file-style: "BSD"
 * c-basic-offset: 4
 * tab-width: 4
 * indent-tabs-mode: nil
 * End:
 */
