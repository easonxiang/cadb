use std::ffi::{CStr, CString, c_char};

unsafe extern "C" {
    fn cadb_sample_query_model(
        host: *const c_char,
        port: u16,
        out_model: *mut c_char,
        out_capacity: usize,
    ) -> i32;
}

fn query_model(host: &str, port: u16) -> Result<String, i32> {
    let host = CString::new(host).map_err(|_| 1)?;
    let mut output = [0 as c_char; 256];
    let status = unsafe {
        cadb_sample_query_model(host.as_ptr(), port, output.as_mut_ptr(),
                                output.len())
    };
    if status != 0 {
        return Err(status);
    }
    let model = unsafe { CStr::from_ptr(output.as_ptr()) };
    Ok(model.to_string_lossy().into_owned())
}

fn main() {
    match query_model("192.168.1.80", 5555) {
        Ok(model) => println!("{model}"),
        Err(code) => eprintln!("cadb error: {code}"),
    }
}
