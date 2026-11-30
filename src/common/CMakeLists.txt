file(GLOB common_src CONFIGURE_DEPENDS
	"*.cpp"
	"logging/*.cpp"
	"platform/*.cpp"
)

# PKG sources are listed explicitly (the non-recursive glob above does not cover pkg/*.cpp).
# They throw PkgException and therefore need exceptions enabled even though the project builds
# with -fno-exceptions.
set(common_pkg_src
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/packageSource.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/pkgDetect.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/ps5Cnt.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/ps5Fih.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/ps5Naps.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/ps5InnerImage.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/ps5OuterPfs.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/ps5Package.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/pkgNodeTree.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/pkgArchiveReader.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/pkgImageReader.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/pkgBlockCache.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/overlayIdentity.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/overlayArchiveReader.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/kraken/bitReader.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/kraken/huffman.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/kraken/entropyArray.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/kraken/huffmanTables.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/kraken/codeLengthsOldForm.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/kraken/storedArraysDecode.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/kraken/chunkFrame.cpp"
	"${CMAKE_CURRENT_SOURCE_DIR}/pkg/kraken/fullBlockGeneral.cpp"
)

# archive.cpp includes pkg headers whose inline PkgFail() throws, so it needs exceptions too.
set(common_exception_src
	${common_pkg_src}
	"${CMAKE_CURRENT_SOURCE_DIR}/archive.cpp"
)

if(KYTY_CLANG_CL OR MSVC)
	set_source_files_properties(${common_exception_src} PROPERTIES COMPILE_OPTIONS "/EHsc")
elseif(CLANG OR GCC)
	set_source_files_properties(${common_exception_src} PROPERTIES COMPILE_OPTIONS "-fexceptions")
endif()

file(GLOB_RECURSE common_headers CONFIGURE_DEPENDS "*.h")

if(KYTY_CLANG_CL)
	set_source_files_properties(${common_src} PROPERTIES COMPILE_FLAGS "-Wno-pragma-pack")
endif()

add_library(common STATIC ${common_src} ${common_pkg_src} ${common_headers})

if(LINUX)
	set_property(SOURCE assert.cpp hostException.cpp APPEND PROPERTY COMPILE_OPTIONS -fexceptions)
endif()

target_include_directories(common
	PUBLIC ${KYTY_SOURCE_DIR}
	PRIVATE
		${KYTY_THIRD_PARTY_DIR}/cpuinfo/include
)

target_link_libraries(common
	PUBLIC
		fmt::fmt
		Tracy::TracyClient
	PRIVATE
		cpuinfo
		kyty_git_version
		spdlog::spdlog
		ZArchive::zarchive
)

get_property(inc_headers TARGET common PROPERTY INCLUDE_DIRECTORIES)
set(check_headers ${CMAKE_CURRENT_SOURCE_DIR})

clang_tidy_check(common "" "${check_headers}" "${inc_headers}")
include_what_you_use(common "${inc_headers}")
