cmake_minimum_required(VERSION 3.16)
# The NextIoT component is this example's grandparent folder (the library).
# A project of your own: copy the "nextiot" folder into its components/.
set(EXTRA_COMPONENT_DIRS "../..")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(nextiot_dashboard_controls)
