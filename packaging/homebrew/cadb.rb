# Homebrew formula for libcadb, published via the weenas/homebrew-tap tap:
#   brew install weenas/tap/cadb
# The url points at the v0.4.0 tag tarball; sha256 must be updated to that
# tarball's hash once the tag is pushed (it cannot be known beforehand),
# then copied to Formula/cadb.rb in the tap repository. See README.md in
# this directory. To try locally:
#   brew install --build-from-source ./packaging/homebrew/cadb.rb
class Cadb < Formula
  desc "Lightweight C11 client library for talking directly to adbd over TCP"
  homepage "https://github.com/weenas/cadb"
  url "https://github.com/weenas/cadb/archive/refs/tags/v0.4.0.tar.gz"
  sha256 "a09571a16e2e3908a99a56877a681c98f4e951704384888106b7fc943ddd7702"
  license "MIT"
  head "https://github.com/weenas/cadb.git", branch: "main"

  depends_on "cmake" => :build

  def install
    args = %W[
      -DBUILD_SHARED_LIBS=ON
      -DCADB_BUILD_TESTS=OFF
      -DCADB_BUILD_EXAMPLES=OFF
      -DCADB_BUILD_PAIRING=ON
      -DCADB_ENABLE_INSTALL=ON
    ]
    system "cmake", "-S", ".", "-B", "build", *args, *std_cmake_args
    system "cmake", "--build", "build"
    system "cmake", "--install", "build"
  end

  test do
    (testpath/"test.c").write <<~C
      #include <cadb/cadb.h>
      #include <stdio.h>
      int main(void) {
        printf("%s\\n", cadb_version_string());
        return cadb_version_number() == 0u;
      }
    C
    system ENV.cc, "test.c", "-I#{include}", "-L#{lib}", "-lcadb", "-o", "test"
    assert_match version.to_s, shell_output("./test")
    assert_match "cadb #{version}", shell_output("#{bin}/cadb version")
  end
end
