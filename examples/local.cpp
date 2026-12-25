// A local tree, a callable stored in a Var, and a two-stage C++ pipeline.
#include <ve/core/asset.h>
#include <ve/core/command.h>
#include <ve/core/pipeline.h>
#include <iostream>

int main()
{
    auto* tick = ve::d("system/tick");
    tick->set(0);
    tick->onChanged(tick, [](const ve::Var& value, const ve::Var& previous) {
        std::cout << "tick " << previous.toInt() << " -> " << value.toInt() << '\n';
    });

    ve::Data catalog;
    catalog.set("models/arm6/dof", 6);
    ve::asset::mount("catalog", ve::Asset::fromData(&catalog));
    std::cout << "arm6 DOF " << ve::a("catalog/models/arm6/dof")->getInt() << '\n';

    ve::Var twice = ve::Var::callable([](int x) { return x * 2; });
    ve::command::reg("job.compute", [twice](ve::Data*, ve::Data* in, ve::Data* out) {
        out->set("result", twice.invoke(in->get("x")));
        return ve::Result::ok();
    });

    // The first command's output is the next stage's input.
    ve::Data intermediate;
    ve::Pipeline work;
    work.inputData()->set("x", 21);
    work.add(ve::command::create("job.compute"))
        ->setContextDatas(work.contextData(), work.inputData(), &intermediate);
    work.addProc([tick](ve::Data*, ve::Data* in, ve::Data* out) {
        tick->set(in->get("result"));
        out->set("tick", tick->get());
        return ve::Result::ok();
    })->setContextDatas(work.contextData(), &intermediate, work.outputData());
    work.sync();
    return work.result().isSuccess() && work.outputData()->get("tick").toInt() == 42 ? 0 : 1;
}
