# Draft Homebrew formula for libcadb.
#
# This file is not yet submitted to homebrew-core or published in a tap.
# To try it locally:
#   brew install --build-from-source ./packaging/homebrew/cadb.rb
#   brew test cadb
# Before publishing, bump url/sha256 to the release being packaged and
# re-run `brew audit --strict cadb` plus `brew test cadb`.
class Cadb < Formula
  desc "Lightweight C11 client library for talking directly to adbd over TCP"
  homepage "https://github.com/weenas/cadb"
  url "https://github.com/weenas/cadb/archive/refs/tags/v0.3.0.tar.gz"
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
  end
end
