0.34.1: Players and doors stay with distant vehicles; two clashes with SWQoL fixed.

0.34.0: Much faster multiplayer, most of all on slower PCs; fewer crashes, less memory.

0.33.0: Objects no longer fly off when joining; fewer freezes on servers and workbenches.

0.32.2: Faster servers; saves no longer empty vehicles; forest fires visible; fast saves optional.

0.32.1: No black lines with MSAA and motion blur; camera screens cost less.

0.32.0: Fast Spawn built in; F11 fullscreen; fewer crashes; parallel server radio; seats fixed.

0.31.2: Fixes joining crashes from 0.31.0 with vehicles that use modded parts.

0.31.1: Fixes a crash when joining servers whose vehicles use modded parts.

0.31.0: Supports v1.15.33; full-screen map keeps the world's pace; smoother multiplayer; faster logic view.

0.30.5: Multiplayer players no longer all crash at once when a vehicle catches fire.

0.30.4: Updated for v1.15.32; faster multiplayer clients; SMAA and MSAA options; two crashes fixed.

0.30.3: Updated for v1.15.29; features stay on through game updates that don't change them.

0.30.2: Big ships and few-core PCs run faster; sounds no longer cut off early.

0.30.1: Anti-aliasing and bloom work again; stacked weapon sounds no longer clip.

0.30.0: Updated for v1.15.28; modded engine sounds play again; dedicated server text-box crash fixed.

0.29.0: Crashes, fires and leaks run much faster; explosions hit the right vehicle part.

0.28.3: Experimental setting splits long trains across threads; rail-connected vehicles always tick together.

0.28.2: Multithreaded Lua, parallel radio and stability fixes work again after November 28's update.

0.28.1: Fixes players dying in fast enclosed vehicles (trains) when their game falls behind the host and catches up: catch-up no longer skips physics steps while your character is moving, which made the vehicle jump around you. Catching up while standing still is as fast as before.

0.28.0: Fallen trees stay where players see them on dedicated servers: vehicles no longer shove fallen trunks on the server, exactly as on players' games, and trunks get the same spin on both sides.

0.27.0: Runs on SWML dedicated servers with all performance features; multiplayer stability fixes.

0.26.14: Multithread Lua, on by default; fewer, clearer settings; your changes still apply.

0.26.13: Supports Stormworks v1.15.27; adds optional parallel radio processing.

0.26.12: Fix seabed memory leaks and audio profiler freezes.

0.26.11: Prevent audio profiler freezes and excessive memory usage.

0.26.10: Fix microcontroller formula faults during parallel vehicle logic.

0.26.9: Improve parallel vehicle logic stability and optional logging.

0.26.8: Reduce idle CPU usage without changing simulation timing.

0.26.7: Add optional vehicle logic performance monitoring.

0.26.6: Improve multiplayer catch-up while using workbenches and maps.

0.26.5: Improve worker scheduling stability and disable early physics launch.

0.26.4: Make early physics launch configurable.

0.26.2: Prevent freezes when contact callbacks destroy objects.

0.26.1: Prevent crashes from removed character sensors.

0.26.0: Move wheel adjustments and multiplayer pushing to their dedicated mods.

0.25.11: Prevent crashes while draining contact events.

0.25.10: Preserve native control of held objects.

0.25.9: Improve multiplayer pushing of large vehicles.

0.25.8: Improve client collision accuracy during multiplayer pushing.

0.25.7: Add optional multiplayer contact monitoring.

0.25.6: Use native contact handling for movable objects.

0.25.5: Add optional object support monitoring.

0.25.3: Add optional character contact monitoring.

0.25.2: Prevent remote characters from shoving dynamic objects on hosts.

0.25.1: Share local character information with compatible mods.

0.25.0: Prepare joining player vehicle data in parallel.

0.24.0: Preserve local character collisions on moving vehicles.

0.23.0: Add optional faster character collision handling.

0.22.22: Reduce unnecessary performance logging.

0.22.21: Add optional distant vehicle performance logging.

0.22.20: Speed up vehicle body containment searches.

0.22.19: Speed up physics island grouping.

0.22.18: Update eligible body transforms in parallel.

0.22.17: Improve optional distant physics monitoring.

0.22.16: Improve distant physics monitoring and broadphase performance.

0.22.15: Correct deferred water-ray scheduling.

0.22.14: Speed up nearby vehicle containment checks.

0.22.13: Predict eligible body motion in parallel.

0.22.12: Disable sphere caching by default.

0.22.11: Correct sphere cache checks.

0.22.10: Improve sphere caching when bodies move.

0.22.9: Improve sphere caching during world loading.

0.22.8: Cast hull water rays in parallel.

0.22.7: Refresh cached bounds after body movement.

0.22.6: Reduce containment checks and empty contact processing.

0.22.5: Restore compatibility after the game update.

0.22.4: Support the updated game build.

0.22.3: Add optional performance profiling.

0.22.2: Keep connected seats and doors with distant vehicles.

0.22.1: Improve distant vehicle grouping.

0.22.0: Add optional reduced-frequency physics for distant AI ships.

0.21.0: Synchronize distant AI scheduling between multiplayer peers.

0.20.3: Add optional distant AI performance comparison.

0.20.2: Preserve forces when reducing distant AI updates.

0.20.1: Improve distant AI group detection.

0.20.0: Add optional reduced-frequency logic for distant AI vehicles.

0.19.0: Reduce unnecessary collisions for distant seated NPCs.

0.18.4: Add optional vehicle distance performance logging.

0.18.3: Update particle emitters in parallel.

0.18.2: Compute physics bounds in parallel and reuse hull buffers.

0.18.1: Correct parallel hull task scheduling.

0.18.0: Process hull forces across multiple threads.

0.17.2: Improve optional collision performance logging.

0.15.0: Accelerate multiplayer catch-up while seated or spawning.

0.14.1: Clear stale remote character sensor contacts.

0.14.0: Skip unnecessary remote character collision work.

0.13.7: Reduce passive wheel resistance while preserving braking.

0.13.0: Support compatible vehicle batching from Realistic Aero.

0.12.1: Prevent shared mesh reference races during parallel rendering.
