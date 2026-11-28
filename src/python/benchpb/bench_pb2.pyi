from google.protobuf.internal import containers as _containers
from google.protobuf import descriptor as _descriptor
from google.protobuf import message as _message
from collections.abc import Iterable as _Iterable, Mapping as _Mapping
from typing import ClassVar as _ClassVar, Optional as _Optional, Union as _Union

DESCRIPTOR: _descriptor.FileDescriptor

class JobRequest(_message.Message):
    __slots__ = ("job_id", "strategy_start", "strategy_count", "bars", "dataset", "ship_data", "high", "low", "close", "volume")
    JOB_ID_FIELD_NUMBER: _ClassVar[int]
    STRATEGY_START_FIELD_NUMBER: _ClassVar[int]
    STRATEGY_COUNT_FIELD_NUMBER: _ClassVar[int]
    BARS_FIELD_NUMBER: _ClassVar[int]
    DATASET_FIELD_NUMBER: _ClassVar[int]
    SHIP_DATA_FIELD_NUMBER: _ClassVar[int]
    HIGH_FIELD_NUMBER: _ClassVar[int]
    LOW_FIELD_NUMBER: _ClassVar[int]
    CLOSE_FIELD_NUMBER: _ClassVar[int]
    VOLUME_FIELD_NUMBER: _ClassVar[int]
    job_id: int
    strategy_start: int
    strategy_count: int
    bars: int
    dataset: str
    ship_data: bool
    high: _containers.RepeatedScalarFieldContainer[float]
    low: _containers.RepeatedScalarFieldContainer[float]
    close: _containers.RepeatedScalarFieldContainer[float]
    volume: _containers.RepeatedScalarFieldContainer[int]
    def __init__(self, job_id: _Optional[int] = ..., strategy_start: _Optional[int] = ..., strategy_count: _Optional[int] = ..., bars: _Optional[int] = ..., dataset: _Optional[str] = ..., ship_data: _Optional[bool] = ..., high: _Optional[_Iterable[float]] = ..., low: _Optional[_Iterable[float]] = ..., close: _Optional[_Iterable[float]] = ..., volume: _Optional[_Iterable[int]] = ...) -> None: ...

class StrategyResult(_message.Message):
    __slots__ = ("s", "trades", "wins", "losses", "final_equity", "max_dd")
    S_FIELD_NUMBER: _ClassVar[int]
    TRADES_FIELD_NUMBER: _ClassVar[int]
    WINS_FIELD_NUMBER: _ClassVar[int]
    LOSSES_FIELD_NUMBER: _ClassVar[int]
    FINAL_EQUITY_FIELD_NUMBER: _ClassVar[int]
    MAX_DD_FIELD_NUMBER: _ClassVar[int]
    s: int
    trades: int
    wins: int
    losses: int
    final_equity: float
    max_dd: float
    def __init__(self, s: _Optional[int] = ..., trades: _Optional[int] = ..., wins: _Optional[int] = ..., losses: _Optional[int] = ..., final_equity: _Optional[float] = ..., max_dd: _Optional[float] = ...) -> None: ...

class JobResponse(_message.Message):
    __slots__ = ("job_id", "results", "compute_ns", "decode_ns")
    JOB_ID_FIELD_NUMBER: _ClassVar[int]
    RESULTS_FIELD_NUMBER: _ClassVar[int]
    COMPUTE_NS_FIELD_NUMBER: _ClassVar[int]
    DECODE_NS_FIELD_NUMBER: _ClassVar[int]
    job_id: int
    results: _containers.RepeatedCompositeFieldContainer[StrategyResult]
    compute_ns: int
    decode_ns: int
    def __init__(self, job_id: _Optional[int] = ..., results: _Optional[_Iterable[_Union[StrategyResult, _Mapping]]] = ..., compute_ns: _Optional[int] = ..., decode_ns: _Optional[int] = ...) -> None: ...

class EchoMsg(_message.Message):
    __slots__ = ("payload",)
    PAYLOAD_FIELD_NUMBER: _ClassVar[int]
    payload: bytes
    def __init__(self, payload: _Optional[bytes] = ...) -> None: ...
