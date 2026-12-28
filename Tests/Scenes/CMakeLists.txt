# Tests/Scenes/: benchmark reference scenes, each an editor project with opt-in targets that bring
# its content (Sponza and ABeautifulGame fetch it, ForestBench and AnimationBench generate it into the
# build root). Each subdirectory's README.md says how to fetch or stage it and how to open it.

add_subdirectory(Sponza)
add_subdirectory(ABeautifulGame)
add_subdirectory(ForestBench)
add_subdirectory(AnimationBench)
