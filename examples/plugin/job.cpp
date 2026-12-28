#include <ve/core/command.h>
#include <ve/core/module.h>
#include <ve/core/res.h>
#include <ve/core/schema.h>
#include <stdexcept>

class JobModule : public ve::Module {
    void init() override
    {
        // The shard contains compute/instruction and its local definitions.
        auto json = std::string(ve::res::read("example/job.json"));
        if (!ve::command::factory().mount("job", ve::schema::JsonS::toAsset(json)))
            throw std::runtime_error("Cannot mount job instructions");

        ve::command::reg("job.compute", [](ve::Data*, ve::Data* in, ve::Data* out) {
            auto* arg = in->find("x");
            if (!arg && in->first() && in->first()->name().empty()) arg = in->first();
            const auto x = arg && arg->get().isInt() ? arg->get().toInt64() : -1;
            if (x < 0 || x > 100) {
                out->set("field", "x");
                return ve::Result::fail(-2, "x must be between 0 and 100");
            }
            out->set("result", x * 2);
            return ve::Result::ok();
        });
    }
};

VE_REGISTER_MODULE(example.job, JobModule)
