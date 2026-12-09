# Find squashfs-tools
# This module defines:
# SQUASHFS_TOOLS_FOUND - True if mksquashfs and unsquashfs are found
# MKSQUASHFS_EXECUTABLE - Path to mksquashfs executable
# UNSQUASHFS_EXECUTABLE - Path to unsquashfs executable

find_program(MKSQUASHFS_EXECUTABLE
    NAMES mksquashfs
    PATHS
        /usr/bin
        /usr/local/bin
        /opt/local/bin
)

find_program(UNSQUASHFS_EXECUTABLE
    NAMES unsquashfs
    PATHS
        /usr/bin
        /usr/local/bin
        /opt/local/bin
)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(SquashfsTools
    REQUIRED_VARS 
        MKSQUASHFS_EXECUTABLE
        UNSQUASHFS_EXECUTABLE
) 