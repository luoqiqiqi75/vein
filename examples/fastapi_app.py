"""From the repository root, run python -m uvicorn examples.fastapi_app:app --port 12199."""
from fastapi import FastAPI
import ve
from ve.transport.fastapi import attach_to
from examples.server import register_example

app = FastAPI()
register_example()


@app.get("/dashboard")
def dashboard():
    return {"status": ve.d("system/status").get(), "tick": ve.d("system/tick").get()}


# Keep the application's own route and expose the same state via /ve and /ws.
attach_to(app)
