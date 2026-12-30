"""From the repository root, run python -m uvicorn examples.fastapi_app:app --port 12199."""
from fastapi import FastAPI
from fastapi.middleware.cors import CORSMiddleware
import ve
from ve.transport.fastapi import attach_to
from examples.server import register_example

_ORIGINS = ["http://127.0.0.1:8000", "http://localhost:8000"]

app = FastAPI()
app.add_middleware(
    CORSMiddleware,
    allow_origins=_ORIGINS,
    allow_credentials=True,
    allow_methods=["*"],
    allow_headers=["*"],
)
register_example()
ve.d("ve/service/node/server/http/config/origins").from_native(_ORIGINS, ve.COPY_STRICT)


@app.get("/dashboard")
def dashboard():
    return {"status": ve.d("system/status").get(), "tick": ve.d("system/tick").get()}


# Keep the application's own route and expose the same state via /ve and /ws.
attach_to(app)
