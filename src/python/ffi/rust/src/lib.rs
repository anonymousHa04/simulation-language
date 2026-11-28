//! `tlb_rust.run_strategies(high, low, close, volume, start, count)` (SPEC §6.4).
//! Inputs are any C-contiguous 1-D buffers (numpy float64 x3, uint32), read zero-copy.
//! Returns [(s, trades, wins, losses, final_equity, max_dd), ...] like the C++ ffi binding.
//! The GIL is released while the kernel runs.

use pyo3::buffer::{Element, PyBuffer};
use pyo3::exceptions::PyValueError;
use pyo3::prelude::*;

fn view<'a, T: Element>(b: &'a PyBuffer<T>, n: usize, name: &str) -> PyResult<&'a [T]> {
    if b.dimensions() != 1 || !b.is_c_contiguous() || b.item_count() != n {
        return Err(PyValueError::new_err(format!("{name}: expected a C-contiguous 1-D buffer of length {n}")));
    }
    // SAFETY: the PyBuffer keeps the export alive (no resize/free) for 'a; layout checked above.
    Ok(unsafe { std::slice::from_raw_parts(b.buf_ptr() as *const T, n) })
}

#[pyfunction]
fn run_strategies(
    py: Python<'_>,
    high: &Bound<'_, PyAny>,
    low: &Bound<'_, PyAny>,
    close: &Bound<'_, PyAny>,
    volume: &Bound<'_, PyAny>,
    start: usize,
    count: usize,
) -> PyResult<Vec<(usize, u64, u64, u64, f64, f64)>> {
    let (hb, lb, cb) = (PyBuffer::<f64>::get(high)?, PyBuffer::<f64>::get(low)?, PyBuffer::<f64>::get(close)?);
    let vb = PyBuffer::<u32>::get(volume)?;
    let n = cb.item_count();
    if n == 0 {
        return Err(PyValueError::new_err("close: empty"));
    }
    let (h, l, c, v) = (view(&hb, n, "high")?, view(&lb, n, "low")?, view(&cb, n, "close")?, view(&vb, n, "volume")?);
    let r = py.detach(|| {
        (start..start + count)
            .map(|s| {
                let r = tlb::run_strategy(s, h, l, c, v);
                (r.s, r.trades, r.wins, r.losses, r.final_equity, r.max_dd)
            })
            .collect()
    });
    Ok(r)
}

#[pymodule]
fn tlb_rust(m: &Bound<'_, PyModule>) -> PyResult<()> {
    m.add_function(wrap_pyfunction!(run_strategies, m)?)
}
