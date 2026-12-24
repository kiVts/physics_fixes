cmake_minimum_required(VERSION 3.24)
project(physics_fixes LANGUAGES C CXX)

# Needs the SWML repo: cmake -B build -A x64 -DSWML_SDK_DIR=path/to/swml/sdk -DSWML_GAME_DATA_DIR=path/to/generated/headers
set(SWML_SDK_DIR "" CACHE PATH "SWML SDK folder (the one with SwmlMod.cmake)")
if(NOT EXISTS "${SWML_SDK_DIR}/SwmlMod.cmake")
  message(FATAL_ERROR "Set SWML_SDK_DIR to the SWML SDK folder")
endif()
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
add_subdirectory("${SWML_SDK_DIR}" swml_sdk)

include(FetchContent)
set(LIBDEFLATE_BUILD_SHARED_LIB OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_GZIP OFF CACHE BOOL "" FORCE)
set(LIBDEFLATE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(libdeflate GIT_REPOSITORY https://github.com/ebiggers/libdeflate.git GIT_TAG v1.24)
FetchContent_MakeAvailable(libdeflate)

swml_add_mod(physics_fixes SOURCES
  src/map_thread.cpp
  src/editbox_font.cpp
  src/mod_sounds.cpp
  src/fast_format.cpp
  src/mp_desync.cpp
  src/connector_log.cpp
  src/lua_skip.cpp
  src/seat_pin.cpp
  src/fall_guard.cpp
  src/frozen_hold.cpp
  src/far_body.cpp
  src/rider_watch.cpp
  src/connector_query.cpp
  src/crew_pin.cpp
  src/network_hooks.cpp
  src/catchup_skip.cpp
  src/body_contain.cpp
  src/hull_tasks.cpp
  src/particles_mt.cpp
  src/tri_empty.cpp
  src/sanity.cpp
  src/render_guard.cpp
  src/mesh_cache.cpp
  src/gl_binds.cpp
  src/tile_walk.cpp
  src/bullet_heap.cpp
  src/narrowphase.cpp
  src/profiler.cpp
  src/census.cpp
  src/broadphase.cpp
  src/solver_log.cpp
  src/sound_mix.cpp
  src/radar_msg.cpp
  src/broadphase_mt.cpp
  src/world.cpp
  src/compound_cache.cpp
  src/mt_dispatch.cpp
  src/render_scratch.cpp
  src/vehicle_mt.cpp
  src/render_bodies.cpp
  src/render_mt.cpp
  src/render_post.cpp
  src/render_smaa.cpp
  src/render_trace.cpp
  src/render_msaa.cpp
  src/render_camera_screens.cpp
  src/render_aa_menu.cpp
  src/window_mode.cpp
  src/sound_fixes.cpp
  src/serialize.cpp
  src/save_files.cpp
  src/save_arriving.cpp
  src/text_index.cpp
  src/update_loop_sleep.cpp
  src/lua_tick.cpp
  src/lua_gate.cpp
  src/unseen_draw.cpp
  src/fast_spawn.cpp
  src/watch.cpp
  src/vehicle_jobs.cpp
  src/arrivals.cpp
  src/sound_jobs.cpp
  src/file_cache.cpp
  src/component_filter.cpp
  src/warmup.cpp
  src/load_heap.cpp
  src/link_pass.cpp
  src/tree_free.cpp
  src/voxel_lookup.cpp
  src/split_links.cpp
  src/link_overlap.cpp
  src/link_overlap.cpp
  src/state_lookup.cpp
  src/sound_profiler.cpp
  src/seabed_query.cpp
  src/logic_batch.cpp
  src/mesh_instancing.cpp
  src/logic_view_cache.cpp
  src/audio_refs.cpp
  src/gone_vehicle.cpp
  src/overlay_cells.cpp
  src/code_range_list.cpp
  src/vehicle_damaged.cpp
  src/breach_skip.cpp
  src/overlay_pool.cpp
  src/area_damage.cpp
  src/breach_flow.cpp
  src/script_events.cpp
  src/breach_clear.cpp
  src/formula_stacks.cpp
  src/mesh_pairs.cpp
  src/mesh_parts.cpp
  src/render_refs.cpp
  src/rain_ray.cpp
  src/phys_pool.cpp
  src/tri_cull.cpp
  src/heat_cache.cpp
  src/puppet_cull.cpp
  src/local_player.cpp
  src/lod.cpp
  src/census_kinds.cpp
  src/far_physics.cpp
  src/cut_probes.cpp
  src/setup.cpp
  src/sphere_cache.cpp
  src/box_contact.cpp
  src/hull_count.cpp
  src/contact_skip.cpp
  src/hull_rays.cpp
  src/contain_walk.cpp
  src/logic_counters.cpp
  src/overlap_physics.cpp
  src/overlap_query.cpp
  src/early_launch.cpp
  src/parallel_guard.cpp
  src/affinity.cpp
  src/box_aabb.cpp
  src/pose_cache.cpp
  src/event_guard.cpp
  src/ai_rays.cpp
  src/fallen_trees.cpp
  src/tree_hits.cpp
  src/addon_stack.cpp
  src/server_event_ring.cpp
  src/server_overlay.cpp
  src/server_meshes.cpp
  src/explosion_body.cpp
  src/addon_api.cpp
  src/icon_guard.cpp
  src/render_event_guard.cpp
  src/near_fires.cpp
  src/save_addons.cpp
)
target_include_directories(physics_fixes PRIVATE src)
target_link_libraries(physics_fixes PRIVATE libdeflate_static)
