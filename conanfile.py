import os
from conan import ConanFile
from conan.tools.files import copy
from conan.tools.cmake import CMake, CMakeToolchain


class Project(ConanFile):
    name = "coco"
    description = "CoCo - microCOntroller COroutines"
    license = "MIT"
    settings = "os", "compiler", "build_type", "arch"
    options = {
        "platform": [None, "ANY"]}
    default_options = {
        "platform": None}
    generators = "CMakeDeps"
    exports_sources = "conanfile.py", "CMakeLists.txt", "coco/*", "test/*"


    # check if we are cross compiling
    def cross(self):
        if hasattr(self, "settings_build"):
            return self.settings.os != self.settings_build.os
        return False

    def build_requirements(self):
        if not self.cross():
            # platform is based on a "normal" operating system such as Windows, MacOS, Linux
            self.test_requires("gtest/1.18.0")

    keep_imports = True
    def imports(self):
        # copy dependent libraries into the build folder
        copy(self, "*", src="@bindirs", dst="bin")
        copy(self, "*", src="@libdirs", dst="lib")

    def generate(self):
        tc = CMakeToolchain(self)
        tc.variables["PLATFORM"] = self.options.platform
        tc.generate()

    def build(self):
        cmake = CMake(self)
        cmake.configure()
        cmake.build()

        # run unit tests if CONAN_RUN_TESTS environment variable is set to 1
        if os.getenv("CONAN_RUN_TESTS") == "1" and not self.cross():
            cmake.test()

    def package(self):
        # install from build directory into package directory
        cmake = CMake(self)
        cmake.install()

    def package_info(self):
        self.cpp_info.libs = [self.name]
        platform = str(self.options.platform)
        if platform.startswith("stm32g4"):
            self.cpp_info.exelinkflags = ["-Tlink.ld"]
